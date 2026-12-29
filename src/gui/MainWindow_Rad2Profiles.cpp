// MainWindow_Rad2Profiles.cpp — Profiles → RAD2 Profiles.
// Loads the RAD2 transmit and microphone profiles when transmit goes to a RAD2
// slice, and the band's own when it leaves. Rad2ProfileSwitcher decides; this
// reports the radio to it, loads what it says and keeps its settings.

#include "MainWindow.h"

#ifdef AETHER_ENABLE_RADE_V2

#include "core/AppSettings.h"
#include "core/LogManager.h"
#include "core/backends/RadioCapabilities.h"
#include "models/BandSettings.h"
#include "models/RadioModel.h"
#include "models/SliceModel.h"
#include "models/TransmitModel.h"

#include <QAction>
#include <QActionGroup>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenu>
#include <QStatusBar>
#include <QTimer>

#include <utility>

namespace AetherSDR {

namespace {
const QString kRad2ProfilesKey = QStringLiteral("Rad2Profiles");
constexpr int kRad2ProfilePollMs = 250;
} // namespace

void MainWindow::saveRad2Profiles()
{
    const QString json = QString::fromUtf8(
        QJsonDocument(m_rad2Profiles.toJson()).toJson(QJsonDocument::Compact));
    auto& settings = AppSettings::instance();
    if (settings.value(kRad2ProfilesKey, QString()).toString() == json) { return; }
    settings.setValue(kRad2ProfilesKey, json);
    settings.save();
}

void MainWindow::wireRad2Profiles(QMenu* menu)
{
    m_rad2Profiles.fromJson(QJsonDocument::fromJson(
        AppSettings::instance().value(kRad2ProfilesKey, QString()).toString().toUtf8()).object());

    auto* sub = menu->addMenu(tr("RAD2 Profiles"));
    const auto addChoice = [this, sub](const QString& title, bool mic) {
        auto* list = sub->addMenu(title);
        connect(list, &QMenu::aboutToShow, this, [this, list, mic] {
            list->clear();
            TransmitModel& tx = m_radioModel.transmitModel();
            const QString chosen = mic ? m_rad2Profiles.micProfile() : m_rad2Profiles.txProfile();
            QStringList names = mic ? tx.micProfileList() : tx.profileList();
            if (!chosen.isEmpty() && !names.contains(chosen)) { names.prepend(chosen); }
            auto* group = new QActionGroup(list);
            const auto add = [this, list, group, chosen, mic](const QString& text, const QString& name) {
                auto* act = list->addAction(text);
                act->setCheckable(true);
                act->setChecked(name == chosen);
                group->addAction(act);
                connect(act, &QAction::triggered, this, [this, name, mic] {
                    if (mic) { m_rad2Profiles.setMicProfile(name); }
                    else { m_rad2Profiles.setTxProfile(name); }
                    saveRad2Profiles();
                });
            };
            add(tr("Don't Change"), QString());
            list->addSeparator();
            for (const QString& name : std::as_const(names)) {
                add(QString(name).replace(QLatin1Char('&'), QLatin1String("&&")), name);
            }
        });
    };
    addChoice(tr("Transmit"), false);
    addChoice(tr("Microphone"), true);

    // Polled: the mode, TX slice, band and profiles all arrive separately and in
    // no fixed order, and only a state that has stopped changing may be acted on.
    auto* timer = new QTimer(this);
    timer->setObjectName(QStringLiteral("rad2ProfilePoll"));
    timer->setInterval(kRad2ProfilePollMs);
    connect(timer, &QTimer::timeout, this, &MainWindow::pollRad2Profiles);
    timer->start();
}

void MainWindow::pollRad2Profiles()
{
    // Here too: a diversity pair can be made, or a profile load end, after RAD2 began.
    followRad2Diversity();
    followRad2TuningStep();
    pollRad2AutoTune();

    TransmitModel& tx = m_radioModel.transmitModel();
    const SliceModel* slice = m_radioModel.txSlice();
    if (m_shuttingDown || !m_radioModel.isConnected() || !slice
        || !m_radioModel.backendCapabilities().hasProfiles
        || tx.profileList().isEmpty() || tx.micProfileList().isEmpty()
        || m_radioModel.profileLoadHoldsRadioStateWrites()) {
        m_rad2Profiles.unsettle();
        return;
    }
    const Rad2ProfileSwitcher::State state{
        slice->mode().compare(QLatin1String("RAD2"), Qt::CaseInsensitive) == 0,
        BandSettings::bandForFrequency(slice->frequency()),
        tx.activeProfile(), tx.activeMicProfile(), tx.profileList(), tx.micProfileList()};
    const bool busy = m_radioModel.isRadioTransmitting() || tx.isTransmitting()
        || tx.isMox() || tx.isTuning();
    const Rad2ProfileSwitcher::Action action = m_rad2Profiles.poll(state, busy);
    saveRad2Profiles();
    if (action.isEmpty()) { return; }

    qCInfo(lcRade).noquote() << (state.rad2 ? "RAD2 on" : "RAD2 off") << state.band
                             << "- loading TX profile" << '"' + action.loadTx + '"'
                             << "mic profile" << '"' + action.loadMic + '"';
    if (!action.loadTx.isEmpty()) { tx.loadProfile(action.loadTx); }
    if (!action.loadMic.isEmpty()) { tx.loadMicProfile(action.loadMic); }
    if (action.noneRemembered) {
        statusBar()->showMessage(
            tr("A RAD2 profile is still loaded: AetherSDR doesn't know which one you use on %1 "
               "yet. Pick it once and it will be remembered.").arg(state.band), 15000);
        return;
    }
    QStringList loaded;
    if (!action.loadTx.isEmpty()) { loaded << tr("transmit \"%1\"").arg(action.loadTx); }
    if (!action.loadMic.isEmpty()) { loaded << tr("mic \"%1\"").arg(action.loadMic); }
    statusBar()->showMessage(tr("Profiles loaded: %1").arg(loaded.join(QStringLiteral(", "))), 5000);
}

} // namespace AetherSDR

#endif // AETHER_ENABLE_RADE_V2
