#include "core/Rad2ProfileSwitcher.h"

namespace AetherSDR {

Rad2ProfileSwitcher::Action Rad2ProfileSwitcher::poll(const State& state, bool busy)
{
    if (m_agreeing > 0 && state == m_last) {
        ++m_agreeing;
    } else {
        m_last = state;
        m_agreeing = 1;
    }
    Action action;
    if (busy || m_agreeing < kActPolls) { return action; }

    if (state.rad2 != m_rad2) {
        m_rad2 = state.rad2;
        m_agreeing = 0;  // the load's own reports are next
        if (state.rad2) {
            if (state.tx != m_tx && state.txProfiles.contains(m_tx)) { action.loadTx = m_tx; }
            if (state.mic != m_mic && state.micProfiles.contains(m_mic)) { action.loadMic = m_mic; }
            return action;
        }
        // Only what is still ours to undo.
        const Remembered before = m_byBand.value(state.band);
        if (!m_tx.isEmpty() && state.tx == m_tx) {
            if (state.txProfiles.contains(before.tx)) { action.loadTx = before.tx; }
            else { action.noneRemembered = true; }
        }
        if (!m_mic.isEmpty() && state.mic == m_mic) {
            if (state.micProfiles.contains(before.mic)) { action.loadMic = before.mic; }
            else { action.noneRemembered = true; }
        }
        return action;
    }

    if (!state.rad2 && m_agreeing >= kLearnPolls && !state.band.isEmpty()) {
        Remembered& own = m_byBand[state.band];
        if (!state.tx.isEmpty() && state.tx != m_tx) { own.tx = state.tx; }
        if (!state.mic.isEmpty() && state.mic != m_mic) { own.mic = state.mic; }
    }
    return action;
}

QJsonObject Rad2ProfileSwitcher::toJson() const
{
    QJsonObject bands;
    for (auto it = m_byBand.cbegin(); it != m_byBand.cend(); ++it) {
        bands.insert(it.key(), QJsonObject{{QStringLiteral("tx"), it->tx},
                                           {QStringLiteral("mic"), it->mic}});
    }
    return {{QStringLiteral("tx"), m_tx}, {QStringLiteral("mic"), m_mic},
            {QStringLiteral("inRad2"), m_rad2}, {QStringLiteral("bands"), bands}};
}

void Rad2ProfileSwitcher::fromJson(const QJsonObject& json)
{
    const QString standard = QLatin1String(kDefaultProfile);
    m_tx = json.value(QStringLiteral("tx")).toString(standard);
    m_mic = json.value(QStringLiteral("mic")).toString(standard);
    m_rad2 = json.value(QStringLiteral("inRad2")).toBool(false);
    m_byBand.clear();
    const QJsonObject bands = json.value(QStringLiteral("bands")).toObject();
    for (auto it = bands.begin(); it != bands.end(); ++it) {
        const QJsonObject own = it.value().toObject();
        m_byBand.insert(it.key(), {own.value(QStringLiteral("tx")).toString(),
                                   own.value(QStringLiteral("mic")).toString()});
    }
    m_agreeing = 0;
}

} // namespace AetherSDR
