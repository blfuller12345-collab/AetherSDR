// MainWindow_NightBlank.cpp — View → Night Blanking Settings (w5blf-custom).
// NightBlanker covers the window at night; this TU adds the menu entry and
// publishes the schedule on aethersdr/nightblank/schedule so SOS blanks its
// dashboard on the same hours. Published on change, on MQTT connect, and
// every five minutes (SOS keeps the most recently changed schedule).

#include "MainWindow.h"
#include "NightBlanker.h"

#include "models/RadioModel.h"
#include "models/TransmitModel.h"
#ifdef HAVE_MQTT
#include "core/MqttClient.h"
#endif

#include <QAction>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenu>
#include <QSysInfo>
#include <QTimer>

namespace AetherSDR {

namespace {
const QString kNightBlankTopic = QStringLiteral("aethersdr/nightblank/schedule");
constexpr int kNightBlankRepublishMs = 5 * 60 * 1000;
} // namespace

void MainWindow::setupNightBlanking(QMenu* viewMenu)
{
    m_nightBlanker = new NightBlanker(this, [this] {
        const TransmitModel& tx = m_radioModel.transmitModel();
        return tx.isTransmitting() || tx.isMox() || tx.isTuning();
    });
    QAction* settingsAct = viewMenu->addAction(tr("Night Blanking Settings..."));
    connect(settingsAct, &QAction::triggered, this, [this] { m_nightBlanker->editSchedule(this); });
    connect(m_nightBlanker, &NightBlanker::scheduleChanged, this,
            [this](const NightBlankSchedule&) { publishNightBlankSchedule(); });
    auto* republish = new QTimer(this);
    republish->setInterval(kNightBlankRepublishMs);
    connect(republish, &QTimer::timeout, this, &MainWindow::publishNightBlankSchedule);
    republish->start();
}

void MainWindow::publishNightBlankSchedule()
{
#ifdef HAVE_MQTT
    if (!m_mqttClient || !m_nightBlanker || !m_mqttClient->isConnected()) { return; }
    QJsonObject payload = m_nightBlanker->schedule().toJson();
    payload["station"] = QSysInfo::machineHostName();
    m_mqttClient->publish(kNightBlankTopic, QJsonDocument(payload).toJson(QJsonDocument::Compact));
#endif
}

} // namespace AetherSDR
