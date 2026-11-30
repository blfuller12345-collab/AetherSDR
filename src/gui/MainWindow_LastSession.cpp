// MainWindow_LastSession.cpp — Profiles → Restore Last Session on Startup.
// On quit the radio saves the whole operating setup (panadapters, slices,
// diversity, antennas, audio) into a global profile; the first connect after
// the next launch loads it back. The radio stores and replays the setup, so
// this adds no client-side copy of radio state.

#include "MainWindow.h"

#include "core/AppSettings.h"
#include "core/LogManager.h"
#include "core/backends/ProfileRequest.h"
#include "core/backends/RadioCapabilities.h"
#include "core/backends/RadioControlTypes.h"
#include "core/backends/ReceiveCommand.h"
#include "models/RadioModel.h"

#include <QAction>
#include <QDateTime>
#include <QEventLoop>
#include <QMenu>
#include <QPointer>
#include <QTimer>

#include <memory>

namespace AetherSDR {

namespace {
const QString kRestoreLastSessionKey = QStringLiteral("RestoreLastSessionOnStartup");
// Waits for the radio's own GUI-client session restore to land first.
constexpr int kLastSessionLoadDelayMs = 1500;
// The profile list must show the saved profile within this window, or the
// launch goes on with whatever the radio restored by itself.
constexpr int kLastSessionLoadWindowMs = 10000;
// Quit waits this long at most for the radio to confirm the save.
constexpr int kLastSessionSaveWaitMs = 2000;
} // namespace

const QString& MainWindow::lastSessionProfileName()
{
    static const QString name = QStringLiteral("ASDR Last Session");
    return name;
}

bool MainWindow::restoreLastSessionEnabled() const
{
    return AppSettings::instance().value(kRestoreLastSessionKey, "True").toString() == "True";
}

void MainWindow::wireLastSessionRestore(QMenu* menu)
{
    auto* act = menu->addAction("Restore Last Session on Startup");
    act->setCheckable(true);
    act->setChecked(restoreLastSessionEnabled());
    act->setToolTip(QStringLiteral(
        "On quit, save panadapters, slices and diversity to the \"%1\" global "
        "profile, and load it the next time AetherSDR connects.")
            .arg(lastSessionProfileName()));
    connect(act, &QAction::toggled, this, [](bool on) {
        AppSettings::instance().setValue(kRestoreLastSessionKey, on ? "True" : "False");
        AppSettings::instance().save();
    });

    // Only the first connect of a launch loads the profile: a reconnect after a
    // network drop keeps what the radio restored for this session.
    connect(&m_radioModel, &RadioModel::sliceConnectEnumerationFinished, this, [this] {
        if (m_lastSessionRestoreDone || !restoreLastSessionEnabled()) {
            return;
        }
        m_lastSessionRestoreDeadlineMs =
            QDateTime::currentMSecsSinceEpoch() + kLastSessionLoadWindowMs;
        QTimer::singleShot(kLastSessionLoadDelayMs, this, [this] { maybeRestoreLastSession(); });
    });
    connect(&m_radioModel, &RadioModel::globalProfilesChanged, this, [this] {
        if (m_lastSessionRestoreDeadlineMs > 0) {
            QTimer::singleShot(kLastSessionLoadDelayMs, this, [this] { maybeRestoreLastSession(); });
        }
    });
    connect(&m_radioModel, &RadioModel::connectionStateChanged, this, [this](bool connected) {
        if (!connected) {
            m_lastSessionRestoreDeadlineMs = 0;
        }
    });
}

void MainWindow::maybeRestoreLastSession()
{
    if (m_lastSessionRestoreDone || m_lastSessionRestoreDeadlineMs == 0 || m_shuttingDown) {
        return;
    }
    if (!restoreLastSessionEnabled() || !m_radioModel.isConnected()) {
        return;
    }
    if (QDateTime::currentMSecsSinceEpoch() > m_lastSessionRestoreDeadlineMs) {
        m_lastSessionRestoreDone = true;
        m_lastSessionRestoreDeadlineMs = 0;
        qCInfo(lcGui).noquote() << "LastSession: no" << lastSessionProfileName()
                                << "profile on the radio yet; keeping the radio's restore";
        return;
    }
    if (!m_radioModel.globalProfiles().contains(lastSessionProfileName())) {
        return;  // list not in yet, or first launch with this option
    }
    m_lastSessionRestoreDone = true;
    m_lastSessionRestoreDeadlineMs = 0;
    qCInfo(lcGui).noquote() << "LastSession: loading global profile" << lastSessionProfileName();
    m_radioModel.loadGlobalProfile(lastSessionProfileName());
}

void MainWindow::saveLastSessionProfile()
{
    if (!restoreLastSessionEnabled() || !m_radioModel.isConnected()
        || !m_radioModel.backendCapabilities().hasProfiles
        || m_radioModel.slices().isEmpty()) {
        return;
    }
    // Quit does not pump the event loop, so wait here (bounded) for the radio
    // to confirm before the disconnect that follows closes the socket.
    // The reply can land after this function returns, so it shares no stack.
    struct SaveWait {
        bool replied{false};
        QPointer<QEventLoop> loop;
    };
    const auto state = std::make_shared<SaveWait>();
    QEventLoop wait;
    state->loop = &wait;
    const ReceiveDispatch sent = m_radioModel.requestProfile(
        {ProfileRequest::Kind::Global, ProfileRequest::Action::Save, lastSessionProfileName()},
        this,
        [state](const RadioControlReply& reply) {
            state->replied = true;
            if (reply.kind != RadioControlReply::Kind::Accepted) {
                qCWarning(lcGui).noquote() << "LastSession: radio refused the save:"
                                           << reply.message;
            }
            if (state->loop) {
                state->loop->quit();
            }
        });
    if (sent == ReceiveDispatch::Unsupported) {
        qCWarning(lcGui) << "LastSession: profile save could not be sent";
        return;
    }
    QTimer::singleShot(kLastSessionSaveWaitMs, &wait, &QEventLoop::quit);
    if (!state->replied) {
        wait.exec(QEventLoop::ExcludeUserInputEvents);
    }
    qCInfo(lcGui).noquote() << "LastSession: saved global profile" << lastSessionProfileName()
                            << (state->replied ? "(confirmed)" : "(no reply before quit)");
}

} // namespace AetherSDR
