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
#include "models/SliceModel.h"
#include "workspace/WorkspaceController.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMenu>
#include <QStatusBar>
#include <QTimer>

namespace AetherSDR {

namespace {
constexpr auto kRadioSetupKey = "RadioLastSetup";
constexpr auto kDimRadioScreenKey = "Ic9700DimRadioScreen";
constexpr auto kSteadyDisplayKey = "Ic9700SteadyDisplay";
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

    wireDualBands();
    wireDigi();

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
    ++m_dualBandToken;
    m_dualBandSwitching = false;
    m_dualBandRestorePending = true;
}

void MainWindow::restoreRadioSetup(bool chosen)
{
    radioSetupDisconnected();
    const QString key = activeRadioSetupKey();
    const bool firstOfLaunch = !m_radioSetupRestoredOnce;
    m_radioSetupRestoredOnce = true;
    if (key.isEmpty() || !m_workspaceController || (!chosen && !firstOfLaunch)) {
        m_radioSetupReady = true;
        syncDualBands();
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
    syncDualBands();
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

// ── One band or both (IC-9700) ───────────────────────────────────────────
//
// The DUAL button, the two canvases and the second panadapter move together:
// pressing the button opens its canvas, and opening a canvas from the
// Workspace menu opens or closes the second band.

namespace {
constexpr int kBandCloseSettleMs = 300;   // let the panadapter leave its canvas first
constexpr int kBandRestoreDelayMs = 2500; // the radio's own settings are read by then
}

QList<QPair<QString, QString>> MainWindow::workspacesForThisRadio() const
{
    QList<QPair<QString, QString>> list = m_workspaceController->workspaceList();
    if (!m_radioModel.isConnected()) { return list; }
    const QStringList hidden = m_radioSetups.setup(activeRadioSetupKey()).hiddenWorkspaces;
    const QString active = m_workspaceController->activeWorkspaceId();
    list.removeIf([&](const QPair<QString, QString>& entry) {
        return entry.first != active && hidden.contains(entry.first);
    });
    return list;
}

void MainWindow::wireDualBands()
{
    connect(&m_radioModel, &RadioModel::capabilitiesChanged, this, [this] { syncDualBands(); });
    connect(&m_radioModel, &RadioModel::sliceRemoved, this, [this](int) {
        QTimer::singleShot(0, this, [this] { syncDualBands(); });
    });
    connect(m_workspaceController, &WorkspaceController::workspacesChanged, this, [this] {
        const QString active = m_workspaceController->activeWorkspaceId();
        if (active == m_dualBandWorkspaceSeen) { return; }
        m_dualBandWorkspaceSeen = active;
        if (m_dualBandSwitching || !m_radioSetupReady || !m_radioModel.hasDualBandSwitch()) { return; }
        const RadioSetupMemory::Setup saved = m_radioSetups.setup(activeRadioSetupKey());
        if (active == saved.dualWorkspace && !m_radioModel.dualBandsOpen()) {
            openSecondBand();
        } else if (active == saved.singleWorkspace && active != saved.dualWorkspace
                   && m_radioModel.dualBandsOpen()) {
            closeSecondBand();
        }
    });
}

void MainWindow::syncDualBands()
{
    if (!m_dualBandLabel || m_shuttingDown) { return; }
    const bool offered = m_radioModel.hasDualBandSwitch();
    const bool open = offered && m_radioModel.dualBandsOpen();
    m_dualBandLabel->setVisible(offered);
    if (m_swapBandLabel) { m_swapBandLabel->setVisible(open); }
    m_dualBandLabel->setStyleSheet(open
        ? QStringLiteral("QLabel { color: #00e060; font-weight: bold; font-size: 24px; }")
        : QStringLiteral("QLabel { color: #404858; font-weight: bold; font-size: 24px; }"));
    m_dualBandLabel->setAccessibleDescription(open ? tr("On") : tr("Off"));

    const bool closedByItself = m_dualBandShown && !open && offered && !m_dualBandSwitching;
    if (open && !m_dualBandShown) {
        m_radioModel.setSteadyRadioDisplay(
            AppSettings::instance().value(kSteadyDisplayKey, "False").toString() == "True");
        m_radioModel.setDimRadioScreen(
            AppSettings::instance().value(kDimRadioScreenKey, "True").toString() == "True");
    }
    m_dualBandShown = open;
    if (!offered) { return; }

    const QString key = activeRadioSetupKey();
    if (m_radioSetups.adoptBandWorkspaces(key, m_workspaceController->workspaceList())) { saveRadioSetups(); }
    const RadioSetupMemory::Setup saved = m_radioSetups.setup(key);
    if (closedByItself && !saved.singleWorkspace.isEmpty()
        && m_workspaceController->activeWorkspaceId() == saved.dualWorkspace) {
        // The knob on the radio, or the panadapter's own close button.
        m_dualBandSwitching = true;
        const quint64 token = ++m_dualBandToken;
        QTimer::singleShot(kBandCloseSettleMs, this, [this, token, id = saved.singleWorkspace] {
            if (token != m_dualBandToken) { return; }
            m_workspaceController->switchWorkspace(id);
            m_dualBandSwitching = false;
        });
        return;
    }
    if (m_dualBandRestorePending && m_radioSetupReady) {
        // Last used with both bands: come back that way.
        m_dualBandRestorePending = false;
        const quint64 token = m_dualBandToken;
        QTimer::singleShot(kBandRestoreDelayMs, this, [this, token] {
            if (token != m_dualBandToken || !m_radioModel.hasDualBandSwitch()) { return; }
            const RadioSetupMemory::Setup setup = m_radioSetups.setup(activeRadioSetupKey());
            if (!setup.dualWorkspace.isEmpty() && !m_radioModel.dualBandsOpen()
                && m_workspaceController->activeWorkspaceId() == setup.dualWorkspace) {
                openSecondBand();
            }
        });
    }
}

bool MainWindow::openSecondBand()
{
    if (m_radioModel.dualBandsOpen()) { return true; }
    // On the canvas the saved arrangement places the panadapter. Going through
    // the layout picker would rearrange the operator's canvas.
    if (m_workspaceController->isEnabled()) {
        if (m_radioModel.createPanadapter()) { return true; }
    } else {
        applyPanLayout(QStringLiteral("2v"), QStringLiteral("1"));
        return true;
    }
    statusBar()->showMessage(tr("The IC-9700 is busy. Try DUAL again in a moment."), 5000);
    return false;
}

void MainWindow::closeSecondBand()
{
    const SliceModel* second = m_radioModel.slice(1);
    if (!second || !m_radioModel.dualBandsOpen()) { return; }
    const QString pan = second->panId();
    if (m_workspaceController->isEnabled()) {
        m_radioModel.removePanadapter(pan);
    } else {
        applyPanLayout(QStringLiteral("1"), QStringLiteral("2v"));
    }
}

void MainWindow::setDualBands(bool on)
{
    if (!m_radioModel.hasDualBandSwitch() || m_dualBandSwitching) { return; }
    if (m_radioModel.isRadioTransmitting()) {
        statusBar()->showMessage(tr("DUAL can't change while transmitting."), 4000);
        return;
    }
    m_dualBandRestorePending = false;
    const QString key = activeRadioSetupKey();
    const QString active = m_workspaceController->activeWorkspaceId();
    if (m_radioSetups.adoptBandWorkspaces(key, m_workspaceController->workspaceList())) { saveRadioSetups(); }
    const RadioSetupMemory::Setup saved = m_radioSetups.setup(key);
    if (on) {
        if (!saved.dualWorkspace.isEmpty() && saved.singleWorkspace.isEmpty()
            && active != saved.dualWorkspace
            && m_radioSetups.setBandWorkspace(key, false, active)) {
            saveRadioSetups();   // the way back, unless another is chosen
        }
        m_dualBandSwitching = true;
        if (!saved.dualWorkspace.isEmpty()) {
            m_workspaceController->switchWorkspace(saved.dualWorkspace);
        }
        openSecondBand();
        m_dualBandSwitching = false;
        return;
    }
    m_dualBandSwitching = true;
    closeSecondBand();
    const quint64 token = ++m_dualBandToken;
    QTimer::singleShot(kBandCloseSettleMs, this, [this, token, id = saved.singleWorkspace] {
        if (token != m_dualBandToken) { return; }
        if (!id.isEmpty() && !m_radioModel.dualBandsOpen()) {
            m_workspaceController->switchWorkspace(id);
        }
        m_dualBandSwitching = false;
        syncDualBands();
    });
}

void MainWindow::chooseBandWorkspace(bool dual, const QString& workspace)
{
    if (!m_radioSetups.setBandWorkspace(activeRadioSetupKey(), dual, workspace)) { return; }
    saveRadioSetups();
    // Show the choice at once when it is the one in use now.
    if (!workspace.isEmpty() && dual == m_radioModel.dualBandsOpen()) {
        m_dualBandSwitching = true;
        m_workspaceController->switchWorkspace(workspace);
        m_dualBandSwitching = false;
    }
}

// TX on the other band: the radio swaps MAIN and SUB, or says why it didn't.
void MainWindow::swapBands()
{
    if (!m_radioModel.dualBandsOpen()) { return; }
    if (m_digiState != DigiState::Off) {
        statusBar()->showMessage(tr("Turn DIGI off first, then swap the bands."), 5000);
        return;
    }
    if (m_radioModel.isRadioTransmitting()) {
        statusBar()->showMessage(tr("The bands can't be swapped while transmitting."), 4000);
        return;
    }
    for (SliceModel* slice : m_radioModel.slices()) {
        if (slice && !slice->isTxSlice()) {
            slice->setTxSlice(true);
            return;
        }
    }
}

void MainWindow::showDualBandMenu(const QPoint& globalPos)
{
    QMenu menu(this);
    const RadioSetupMemory::Setup saved = m_radioSetups.setup(activeRadioSetupKey());
    const auto add = [this, &menu](const QString& title, bool dual, const QString& current) {
        QMenu* sub = menu.addMenu(title);
        QAction* keep = sub->addAction(tr("Don't change canvas"), this,
                                       [this, dual] { chooseBandWorkspace(dual, QString()); });
        keep->setCheckable(true);
        keep->setChecked(current.isEmpty());
        sub->addSeparator();
        for (const auto& [id, label] : workspacesForThisRadio()) {
            QString text = label;
            QAction* item = sub->addAction(text.replace(QLatin1Char('&'), QStringLiteral("&&")), this,
                                           [this, dual, id] { chooseBandWorkspace(dual, id); });
            item->setCheckable(true);
            item->setChecked(id == current);
        }
    };
    add(tr("Canvas for both bands"), true, saved.dualWorkspace);
    add(tr("Canvas for one band"), false, saved.singleWorkspace);
    menu.addSeparator();
    const bool steady = AppSettings::instance().value(kSteadyDisplayKey, "False").toString() == "True";
    const bool dim = AppSettings::instance().value(kDimRadioScreenKey, "True").toString() == "True";
    const auto choose = [this](bool on) {
        auto& settings = AppSettings::instance();
        settings.setValue(kSteadyDisplayKey, on ? "True" : "False");
        settings.save();
        m_radioModel.setSteadyRadioDisplay(on);
    };
    QAction* share = menu.addAction(tr("Show both bands"), this, [choose] { choose(false); });
    share->setCheckable(true);
    share->setChecked(!steady);
    QAction* hold = menu.addAction(tr("Steady radio display (only the band you click moves)"), this,
                                   [choose] { choose(true); });
    hold->setCheckable(true);
    hold->setChecked(steady);
    menu.addSeparator();
    QAction* dark = menu.addAction(tr("Dim the radio's screen while both bands show"));
    dark->setCheckable(true);
    dark->setChecked(dim);
    dark->setEnabled(!steady);
    connect(dark, &QAction::toggled, this, [this](bool on) {
        auto& settings = AppSettings::instance();
        settings.setValue(kDimRadioScreenKey, on ? "True" : "False");
        settings.save();
        m_radioModel.setDimRadioScreen(on);
    });
    menu.exec(globalPos);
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
