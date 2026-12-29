// Each radio comes back the way it was last used: its workspace, and on a radio
// with profiles its global profile. Also the wait for a radio that is still
// starting up, and the MQTT line that says which radio is selected.
#include "MainWindow.h"

#include "ConnectionPanel.h"
#include "core/AppSettings.h"
#include "core/LogManager.h"
#ifdef HAVE_MQTT
#include "core/MqttClient.h"
#endif
#include "workspace/WorkspaceController.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStatusBar>
#include <QTimer>

namespace AetherSDR {

namespace {
constexpr auto kRadioSetupKey = "RadioLastSetup";
constexpr auto kSelectedRadioTopic = "aethersdr/radio/selected";
constexpr int kSelectedRadioPublishMs = 5000;
// The radio restores its own session first; then the profile goes on top.
constexpr int kProfileLoadDelayMs = 1500;
constexpr int kProfileLoadWindowMs = 12000;
} // namespace

QString MainWindow::activeRadioSetupKey() const
{
    return RadioSetupMemory::keyFor(m_radioModel.family(), m_radioModel.serial(),
                                    m_activeRadioTarget.value("id").toString());
}

void MainWindow::saveRadioSetups()
{
    auto& settings = AppSettings::instance();
    settings.setValue(kRadioSetupKey, m_radioSetups.toJson());
    settings.save();
}

void MainWindow::wireRadioSetupMemory()
{
    m_radioSetups.fromJson(AppSettings::instance().value(kRadioSetupKey).toString());

    connect(m_workspaceController, &WorkspaceController::workspacesChanged, this, [this] {
        if (m_radioSetupReady && m_radioModel.isConnected()
            && m_radioSetups.setWorkspace(activeRadioSetupKey(),
                                          m_workspaceController->activeWorkspaceId())) {
            saveRadioSetups();
        }
    });
    connect(&m_radioModel, &RadioModel::profileLoadCompleted, this,
            [this](const QString& type, const QString& name) {
        if (type != QLatin1String("global") || !m_radioModel.isConnected()) {
            return;
        }
        if (name != lastSessionProfileName()
            && m_radioSetups.setProfile(activeRadioSetupKey(), name)) {
            saveRadioSetups();
        }
        if (!m_radioSetupReady && name == m_radioSetupProfile) {
            // The profile may have opened the workspace bound to it; the one
            // that was in use on this radio wins.
            finishRadioSetupRestore();
        }
    });
    connect(&m_radioModel, &RadioModel::globalProfilesChanged, this, [this] {
        if (!m_radioSetupReady) { QTimer::singleShot(0, this, [this] { loadRadioSetupProfile(); }); }
    });
    connect(&m_radioModel, &RadioModel::sliceConnectEnumerationFinished, this, [this] {
        const quint64 token = m_radioSetupToken;
        QTimer::singleShot(kProfileLoadDelayMs, this, [this, token] {
            if (token != m_radioSetupToken) { return; }
            m_radioSetupSlicesIn = true;
            loadRadioSetupProfile();
        });
    });
    connect(&m_radioModel, &RadioModel::connectionStateChanged, this, [this](bool) {
        publishSelectedRadio();
    });

    auto* publish = new QTimer(this);
    publish->setInterval(kSelectedRadioPublishMs);
    connect(publish, &QTimer::timeout, this, &MainWindow::publishSelectedRadio);
    publish->start();
}

void MainWindow::radioSetupDisconnected()
{
    ++m_radioSetupToken;
    m_radioSetupReady = false;
    m_radioSetupSlicesIn = false;
    m_radioSetupProfile.clear();
}

void MainWindow::restoreRadioSetup(bool chosen)
{
    radioSetupDisconnected();
    const QString key = activeRadioSetupKey();
    const bool firstOfLaunch = !m_radioSetupRestoredOnce;
    m_radioSetupRestoredOnce = true;
    if (key.isEmpty() || !m_workspaceController || (!chosen && !firstOfLaunch)) {
        m_radioSetupReady = true;
        return;
    }
    const RadioSetupMemory::Setup saved = m_radioSetups.setup(key);
    if (!saved.workspace.isEmpty()) {
        m_workspaceController->switchWorkspace(saved.workspace);
    }
    if (!m_radioModel.usesFlexCommandPlane()) {
        finishRadioSetupRestore();
        return;
    }
    const auto load = m_radioSetups.profileLoad(key, chosen, !m_lastSessionRestoreDone,
                                                restoreLastSessionEnabled());
    m_radioSetups.setClosedHere(key, false);
    saveRadioSetups();
    if (load == RadioSetupMemory::ProfileLoad::Named) {
        m_lastSessionRestoreDone = true;   // the older saved session must not land on top
        m_radioSetupProfile = saved.profile;
    } else if (load == RadioSetupMemory::ProfileLoad::LastSession) {
        m_radioSetupProfile = lastSessionProfileName();   // MainWindow_LastSession.cpp loads it
    } else {
        finishRadioSetupRestore();
        return;
    }
    const quint64 token = m_radioSetupToken;
    QTimer::singleShot(kProfileLoadWindowMs, this, [this, token] {
        if (token == m_radioSetupToken && !m_radioSetupReady) {
            qCInfo(lcGui).noquote() << "RadioSetup: global profile" << m_radioSetupProfile
                                    << "did not finish loading in time";
            finishRadioSetupRestore();
        }
    });
}

void MainWindow::loadRadioSetupProfile()
{
    if (m_radioSetupReady || !m_radioSetupSlicesIn || m_radioSetupProfile.isEmpty()
        || m_radioSetupProfile == lastSessionProfileName() || m_shuttingDown
        || !m_radioModel.isConnected()
        || !m_radioModel.globalProfiles().contains(m_radioSetupProfile)) {
        return;
    }
    m_radioSetupSlicesIn = false;   // once per connection
    qCInfo(lcGui).noquote() << "RadioSetup: loading global profile" << m_radioSetupProfile;
    m_radioModel.loadGlobalProfile(m_radioSetupProfile);
}

void MainWindow::finishRadioSetupRestore()
{
    m_radioSetupProfile.clear();
    const QString key = activeRadioSetupKey();
    const QString workspace = m_radioSetups.setup(key).workspace;
    if (!workspace.isEmpty()) {
        m_workspaceController->switchWorkspace(workspace);
    }
    m_radioSetupReady = true;
    if (m_radioSetups.setWorkspace(key, m_workspaceController->activeWorkspaceId())) {
        saveRadioSetups();
    }
}

void MainWindow::rememberRadioSetup(bool closing)
{
    if (!m_radioSetupReady || !m_radioModel.isConnected() || !m_workspaceController) {
        return;
    }
    const QString key = activeRadioSetupKey();
    m_radioSetups.setWorkspace(key, m_workspaceController->activeWorkspaceId());
    if (m_radioModel.usesFlexCommandPlane()) {
        const QString active = m_radioModel.activeGlobalProfile();
        if (m_radioSetups.setup(key).profile.isEmpty() && active != lastSessionProfileName()) {
            m_radioSetups.setProfile(key, active);
        }
        m_radioSetups.setClosedHere(key, closing);
    }
    saveRadioSetups();
}

// ── A radio that is still starting up ────────────────────────────────────

bool MainWindow::retryRadioWhileStarting(const QString& reason)
{
    if (m_pendingRadioTarget.isEmpty()) { return false; }
    const QJsonObject path = m_pendingRadioTarget.value("path").toObject();
    if (!RadioBootWait::shouldRetry(path.value("family").toString(), path.value("kind").toString(),
                                    m_radioSwitchStartedMs, QDateTime::currentMSecsSinceEpoch(), reason)) {
        return false;
    }
    if (m_radioSwitchPhase == QLatin1String("waiting")) { return true; }
    qCInfo(lcGui).noquote() << "radio switch: no answer yet, trying again:" << reason;
    m_radioSwitchPhase = QStringLiteral("waiting");
    ++m_radioSwitchAttempt;
    m_connPanel->cancelConnectionAttempt();
    m_userDisconnected = true;
    if (!m_radioModel.isConnected()) {
        if (m_radioModel.isConnectAttemptInFlight()) { awaitRadioTeardown(); }
        m_radioModel.disconnectFromRadio();
    }
    const QString name = m_pendingRadioTarget.value("name").toString(tr("the radio"));
    const QString message = tr("Waiting for %1 to start…").arg(name);
    m_connPanel->setStatusText(message);
    setPanadapterConnectionAnimation(true, message);
    statusBar()->showMessage(message, RadioBootWait::kRetryMs * 2);
    const quint64 generation = m_radioChoiceGeneration;
    QTimer::singleShot(RadioBootWait::kRetryMs, this, [this, generation] {
        if (generation != m_radioChoiceGeneration || m_radioSwitchPhase != QLatin1String("waiting")) {
            return;
        }
        m_radioSwitchPhase.clear();
        continueRadioSwitch(generation);
    });
    scheduleRadioTabRefresh();
    return true;
}

// ── Which radio is selected, for station automation ──────────────────────

void MainWindow::publishSelectedRadio()
{
#ifdef HAVE_MQTT
    if (m_shuttingDown || !m_mqttClient || !m_mqttClient->isConnected()) { return; }
    const bool connecting = !m_pendingRadioTarget.isEmpty();
    const bool connected = !connecting && m_radioModel.isConnected();
    const QJsonObject target = connecting ? m_pendingRadioTarget
        : connected ? m_activeRadioTarget : QJsonObject{};
    QJsonObject payload{
        {"family", connected ? m_radioModel.family()
                             : target.value("path").toObject().value("family").toString()},
        {"name", target.value("name").toString()},
        {"model", connected ? m_radioModel.model() : target.value("model").toString()},
        {"connected", connected},
        {"connecting", connecting}};
    m_mqttClient->publish(kSelectedRadioTopic,
                          QJsonDocument(payload).toJson(QJsonDocument::Compact));
#endif
}

} // namespace AetherSDR
