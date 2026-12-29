#pragma once

#include <QHash>
#include <QString>

namespace AetherSDR {

// What each radio was set up as when it was last used: the workspace that was
// open and, on a radio with profiles, its global profile. Switching radios
// brings the chosen radio's own setup back instead of the other radio's.
class RadioSetupMemory {
public:
    struct Setup {
        QString workspace;
        QString profile;
        // The program was closed on this radio, so the saved last-session
        // profile is newer than the named one.
        bool closedHere{false};
        bool operator==(const Setup&) const = default;
    };
    enum class ProfileLoad { None, Named, LastSession };

    static QString keyFor(const QString& family, const QString& serial, const QString& targetId);

    Setup setup(const QString& key) const { return m_setups.value(key); }
    bool setWorkspace(const QString& key, const QString& workspace);
    bool setProfile(const QString& key, const QString& profile);
    void setClosedHere(const QString& key, bool closed);

    // Which global profile a newly connected radio should load. `chosen` is a
    // radio the operator just picked, as opposed to one that came back by itself.
    ProfileLoad profileLoad(const QString& key, bool chosen, bool firstOfLaunch,
                            bool lastSessionEnabled) const;

    QString toJson() const;
    void fromJson(const QString& json);

private:
    QHash<QString, Setup> m_setups;
};

// Whether a radio that did not answer yet may still be starting up, so the
// connection should be tried again instead of reported as failed.
struct RadioBootWait {
    static constexpr qint64 kWindowMs = 90000;
    static constexpr int kRetryMs = 3000;
    static bool shouldRetry(const QString& family, const QString& pathKind, qint64 startedMs,
                            qint64 nowMs, const QString& reason);
};

} // namespace AetherSDR
