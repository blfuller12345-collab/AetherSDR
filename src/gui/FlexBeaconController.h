#pragma once

// 2m CW beacon on its own slice and panadapter (w5blf-custom).
// ASDR keys the beacon; the station controller (SOS, Node-RED) owns the
// hardware. They talk over MQTT:
//   ASDR -> SOS  w5blf/sos/cmd/flexbeacon   off | paused | hold:<min> | request | running
//   SOS  -> ASDR w5blf/sos/stat/flexbeacon  available | ready | pause:band_check | not_ready:<why>
// ASDR keys only while SOS says "ready" and that word is under 15 s old.
// Design: the "ASDR beacon feature design" doc (18 Dec 2026).

#include "core/backends/SliceLifecycleRequest.h"
#include "core/TxCoordinator.h"

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>

#include <functional>
#include <memory>

namespace AetherSDR {

class MqttClient;
class RadioModel;
class SliceModel;
class TxController;

struct FlexBeaconSettings {
    double frequencyMhz{144.2846};
    QString message{QStringLiteral("VVV DE W5BLF/B EL29GB")};
    int wpm{15};
    int toneSeconds{10};
    int gapSeconds{5};
    int drivePercent{40};      // 10 W out of the Q5 (Bird: 1% = 0.5 W, 10% = 1 W, 40% = 10 W)

    static constexpr double kMinMhz = 144.275;   // FCC 97.203(d) automatic-control segment
    static constexpr double kMaxMhz = 144.300;
    static constexpr int kMaxWpm = 20;
    static constexpr int kMaxDrivePercent = 40; // 10 W ceiling (measured)

    static FlexBeaconSettings load();
    void save() const;
    void clamp();
};

class FlexBeaconController : public QObject {
    Q_OBJECT

public:
    enum class State {
        Off,        // switched off
        Hold,       // off for 30 min after the operator's last PTT
        Paused,     // SOS band check; no beacon slice
        Starting,   // creating the beacon pan and slice
        WaitSos,    // slice ready, waiting for SOS "ready"
        Keying,     // sending the CW message
        Tone,       // long tone
        Gap,        // pause between sends
        Stopping,   // putting the radio back
    };

    FlexBeaconController(RadioModel& radio, QObject* parent = nullptr);
    ~FlexBeaconController() override;

    void setMqttClient(MqttClient* client);
    void handleMqttMessage(const QString& topic, const QByteArray& payload);

    // Manual ON/OFF. ON also cancels a PTT hold.
    void setEnabled(bool on);
    bool isEnabled() const { return m_enabled; }

    // The operator wants to transmit: beacon off for 30 minutes.
    void operatorTookOver();

    // True when the beacon holds the transmitter and an operator key must be
    // refused (and the confirm box shown).
    bool blocksOperatorTransmit(const TxCoordinator::Request* request) const;

    State state() const { return m_state; }
    QString statusText() const;
    QString shortStatus() const;
    int holdMinutesLeft() const;

    FlexBeaconSettings settings() const { return m_settings; }
    void applySettings(const FlexBeaconSettings& settings);

    static constexpr const char* kCmdTopic = "w5blf/sos/cmd/flexbeacon";
    static constexpr const char* kStatTopic = "w5blf/sos/stat/flexbeacon";
    // SOS prop page 2m beacon OFF / ON AIR buttons: "on" | "off" (not retained).
    static constexpr const char* kSetTopic = "w5blf/sos/stat/flexbeacon_set";

signals:
    void changed();

private:
    void tick();
    void setState(State state);
    void publish(bool force = false);
    QString publishWord() const;
    bool sosFresh() const;
    bool sosReady() const;
    bool sosBandCheck() const;

    void startSetup();
    void createBeaconPan();
    bool borrowDiversityPair();
    void returnDiversityPair();
    void onPanCreated(const QString& panId);
    void onSliceCreated(const SliceCreationResult& result);
    void adoptOrCreateSlice();
    void useBeaconSlice(SliceModel* slice);
    void finishSetup();
    void teardown(State after);
    void finishTeardown(State after);
    void stopKeying();

    void beginKeying();
    void beginTone();
    void beginGap();

    void onTransmittingChanged(bool tx);
    SliceModel* beaconSlice() const;

    RadioModel& m_radio;
    QPointer<MqttClient> m_mqtt;
    FlexBeaconSettings m_settings;
    bool m_enabled{false};
    State m_state{State::Off};
    QTimer m_tick;

    QString m_sosWord;
    QElapsedTimer m_sosAge;
    QString m_lastPublished;
    QElapsedTimer m_publishAge;

    qint64 m_holdUntilMs{0};
    qint64 m_retryAtMs{0};
    QString m_problem;

    // Beacon slice and pan
    QString m_panId;
    CreatedSliceReceipt m_receipt;
    int m_sliceId{-1};
    quint64 m_setupGeneration{0};

    // Second diversity pair borrowed when the radio has no free slice:
    // diversity is switched off on its parent (the child slice closes) and
    // switched back on, with the same ESC, when the beacon stops.
    int m_borrowedDivParentId{-1};
    bool m_borrowedEscEnabled{false};
    float m_borrowedEscGain{0.0f};
    float m_borrowedEscPhase{0.0f};

    // What to put back
    int m_prevTxSliceId{-1};
    bool m_savedValid{false};
    int m_savedRfPower{0};
    int m_savedTunePower{0};
    bool m_savedBreakIn{false};
    int m_savedWpm{0};
    bool m_savedSidetone{true};
    int m_savedSidetoneGain{50};

    // Keying
    std::shared_ptr<TxController> m_tx;
    QElapsedTimer m_phaseAge;
    qint64 m_phaseLimitMs{0};
    bool m_sawTx{false};
    QElapsedTimer m_quietAge;
    bool m_ownKeyChange{false};
};

} // namespace AetherSDR
