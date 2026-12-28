#pragma once

#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QStringList>

namespace AetherSDR {

// Decides when the radio's transmit and microphone profiles change with RAD2:
// the chosen RAD2 profiles when transmit goes to a RAD2 slice, and the ones the
// operator used before on that band when it leaves. Holds no radio reference:
// the caller polls it with what the radio reports and loads what it returns.
//
// "Before" is kept per band, because a transmit profile sets the power: going
// back to a 2 m profile on 20 m could overdrive an amplifier. With nothing
// remembered for the band, the RAD2 profiles stay and noneRemembered says so.
//
// It loads on the change only, so a profile the operator picks while in RAD2, or
// one a global profile brings with it, is left alone.
class Rad2ProfileSwitcher {
public:
    // Loaded unless the operator chooses others. A radio without them is left alone.
    static constexpr auto kDefaultProfile = "RAD2";
    // Reports in a row that must agree before a change is acted on, and before the
    // profiles in use are remembered as the band's own. A global profile load
    // reports its mode, band and profiles separately.
    static constexpr int kActPolls = 2;
    static constexpr int kLearnPolls = 12;

    struct State {
        bool rad2{false};  // the TX slice is in RAD2
        QString band;      // of the TX slice
        QString tx;        // the active profiles
        QString mic;
        QStringList txProfiles;
        QStringList micProfiles;
        bool operator==(const State&) const = default;
    };
    struct Action {
        QString loadTx;   // empty = leave it
        QString loadMic;
        bool noneRemembered{false};
        bool isEmpty() const { return loadTx.isEmpty() && loadMic.isEmpty() && !noneRemembered; }
    };

    // busy: transmitting or tuning. Nothing is loaded meanwhile; it is done after.
    Action poll(const State& state, bool busy);
    // What the radio reports is in flux (a profile load) or unknown (no radio).
    void unsettle() { m_agreeing = 0; }

    // The RAD2 profiles; empty = don't change that one.
    QString txProfile() const { return m_tx; }
    QString micProfile() const { return m_mic; }
    void setTxProfile(const QString& name) { m_tx = name; }
    void setMicProfile(const QString& name) { m_mic = name; }

    QJsonObject toJson() const;
    void fromJson(const QJsonObject& json);

private:
    struct Remembered {
        QString tx;
        QString mic;
    };

    QString m_tx{QLatin1String(kDefaultProfile)};
    QString m_mic{QLatin1String(kDefaultProfile)};
    QMap<QString, Remembered> m_byBand;
    bool m_rad2{false};  // as last acted on; persisted, for a quit while in RAD2
    State m_last;
    int m_agreeing{0};
};

} // namespace AetherSDR
