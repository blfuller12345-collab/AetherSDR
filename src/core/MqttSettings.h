#pragma once

#include <QString>
#include <QStringList>
#include <QVector>

namespace AetherSDR {

struct MqttConnectionConfig {
    QString host;
    quint16 port{1883};
    QString username;
    bool useTls{false};
    QString caFile;
};

struct MqttTopicDef {
    QString topic;
    bool displayOnPan{false};
    // Optional name shown on the panadapter overlay instead of the topic's
    // last path segment (#7136).  Empty = use the last segment.
    QString label;
};

// How display-on-pan subscriptions are laid out on the panadapter (#7136).
enum class MqttOverlayLayout {
    SingleLine,   // one line, entries separated by spaces (the original look)
    Stacked,      // one "Label: value" per line, top to bottom
};

struct MqttButtonDef {
    QString label;
    QString topic;
    QString payload;
};

QString mqttKeychainService();
QString mqttKeychainKey();

bool mqttConnectionEnabled();
void saveMqttConnectionEnabled(bool enabled);

MqttConnectionConfig loadMqttConnectionConfig();
void saveMqttConnectionConfig(const MqttConnectionConfig& config);
QString mqttPlaintextPasswordWarning(const QString& host, bool useTls, bool hasPassword);

QVector<MqttTopicDef> parseMqttTopicConfig(const QString& value);
QString serializeMqttTopicConfig(const QVector<MqttTopicDef>& topics);
QVector<MqttTopicDef> loadMqttTopicConfig();
void saveMqttTopicConfig(const QVector<MqttTopicDef>& topics);
QStringList mqttUserSubscriptionTopics(const QVector<MqttTopicDef>& topics);

// Topic list as the JSON array stored under "topics" (and back).  Exposed
// for tests; loadMqttTopicConfig/saveMqttTopicConfig use the same shape.
QString mqttTopicsToJson(const QVector<MqttTopicDef>& topics);
QVector<MqttTopicDef> mqttTopicsFromJson(const QString& json);

// Name drawn on the panadapter for a subscription: its label when set,
// otherwise the topic's last path segment (#7136).
QString mqttTopicDisplayLabel(const MqttTopicDef& def);

MqttOverlayLayout loadMqttOverlayLayout();
void saveMqttOverlayLayout(MqttOverlayLayout layout);

QStringList internalMqttSubscriptionTopics();
QStringList mqttSubscriptionTopics(const QStringList& userTopics);

inline constexpr QLatin1String kCwDecodeTopic   {"aethersdr/cw/decode"};
inline constexpr QLatin1String kCwTransmitTopic {"aethersdr/cw/transmit"};
// Relay scripts forwarding cw/decode into cw/transmit should filter on the
// "aethersdr/..." namespace to avoid a feedback loop.
// Radio-state payload contract: core/MqttRadioState.h. Fields are keyed by
// PRESENCE; `max_power_level` is the client's best ceiling, not always firmware;
// and nothing republishes mid-CWX once tx:true has gone out (a disconnect
// publishes immediately), so the last message can predate the current TX.
inline constexpr QLatin1String kRadioStateTopic {"aethersdr/radio/state"};
inline constexpr QLatin1String kAx25RxTopic     {"aethersdr/ax25/rx"};
inline constexpr QLatin1String kAx25TxTopic     {"aethersdr/ax25/tx"};
// Published when the operator clicks a spot on the panadapter: call,
// frequency, mode and, when known, the beam heading. Payload: core/MqttSpotSelected.h.
inline constexpr QLatin1String kSpotSelectedTopic {"aethersdr/spot/selected"};

// Beam heading from a station controller: "135" or {"heading":135,"band":"2m"}.
// Used by Auto ESC to recall the saved phase/gain for that heading.
inline constexpr QLatin1String kRotorHeadingTopic {"aethersdr/rotor/heading"};

// Load a radio global profile by name from a station controller: the plain
// profile name, or {"name":"2M SSB"}. Loaded through the same path as the
// Profiles menu, so the pans and layout settle the same way (w5blf-custom).
inline constexpr QLatin1String kProfileLoadTopic {"aethersdr/profile/load"};

// Weather readings from SOS, sent on the air by the DIGI button (w5blf):
// {"source":"Davis","tempF":71,"windMph":5,"windDeg":180,"gustMph":9,"humidity":60,
//  "baroInHg":30.01,"rain1hIn":0,"rain24hIn":0.1,"rainDayIn":0}. Unknown = absent or null.
inline constexpr QLatin1String kAprsWeatherTopic {"w5blf/sos/stat/aprswx"};
// SOS to DIGI, every few seconds: "ok", or why nothing may be transmitted
// (lightning, coax open). Silence after SOS has spoken holds the digipeater too.
inline constexpr QLatin1String kDigiPermitTopic {"w5blf/sos/stat/digipermit"};
// DIGI to SOS: each packet the radio heard, "SRC>DEST,DIGI*,WIDE2-1:text". The
// asterisks are the digipeaters that sent it, so the last one is who was heard.
inline constexpr QLatin1String kAprsHeardTopic {"w5blf/sos/cmd/aprsheard"};

// Describes one internal MQTT topic for display in the settings dialog and
// for driving the subscription/publish lists.  Topics with gateable=false
// (antenna alias) are always active and shown grayed-out in the dialog.
struct InternalMqttTopicDef {
    QString topic;
    QString description;
    bool    gateable{true};        // false = always on, not user-disableable
    bool    defaultEnabled{false}; // true = on by default (for topics always-on before per-topic gating was added)
};

const QVector<InternalMqttTopicDef>& internalMqttSubscribeTopicDefs();
const QVector<InternalMqttTopicDef>& internalMqttPublishTopicDefs();

bool isMqttTopicEnabled(const QString& topic);
void setMqttTopicEnabled(const QString& topic, bool enabled);

QStringList internalMqttPublishTopics();
QStringList mqttSubscriptionTopics(const QVector<MqttTopicDef>& userTopics);

QVector<MqttButtonDef> mqttButtonsFromJson(const QString& json);
QString mqttButtonsToJson(const QVector<MqttButtonDef>& buttons);
QVector<MqttButtonDef> loadMqttButtonConfig();
void saveMqttButtonConfig(const QVector<MqttButtonDef>& buttons);

} // namespace AetherSDR
