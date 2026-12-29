#include "RadioSetupMemory.h"

#include <QJsonDocument>
#include <QJsonObject>

namespace AetherSDR {

QString RadioSetupMemory::keyFor(const QString& family, const QString& serial,
                                 const QString& targetId)
{
    const QString identity = serial.isEmpty() ? targetId : serial;
    return family.isEmpty() || identity.isEmpty() ? QString() : family + QLatin1Char(':') + identity;
}

bool RadioSetupMemory::setWorkspace(const QString& key, const QString& workspace)
{
    if (key.isEmpty() || workspace.isEmpty() || m_setups.value(key).workspace == workspace) {
        return false;
    }
    m_setups[key].workspace = workspace;
    return true;
}

bool RadioSetupMemory::setProfile(const QString& key, const QString& profile)
{
    if (key.isEmpty() || profile.isEmpty() || m_setups.value(key).profile == profile) {
        return false;
    }
    m_setups[key].profile = profile;
    return true;
}

void RadioSetupMemory::setClosedHere(const QString& key, bool closed)
{
    if (!key.isEmpty() && (closed || m_setups.contains(key))) {
        m_setups[key].closedHere = closed;
    }
}

RadioSetupMemory::ProfileLoad RadioSetupMemory::profileLoad(
    const QString& key, bool chosen, bool firstOfLaunch, bool lastSessionEnabled) const
{
    if (!chosen && !firstOfLaunch) {
        return ProfileLoad::None;   // a reconnect keeps what the radio restored
    }
    const Setup saved = m_setups.value(key);
    if (firstOfLaunch && lastSessionEnabled && (saved.closedHere || saved.profile.isEmpty())) {
        return ProfileLoad::LastSession;
    }
    return saved.profile.isEmpty() ? ProfileLoad::None : ProfileLoad::Named;
}

QString RadioSetupMemory::toJson() const
{
    QJsonObject radios;
    for (auto it = m_setups.cbegin(); it != m_setups.cend(); ++it) {
        radios[it.key()] = QJsonObject{{"workspace", it->workspace}, {"profile", it->profile},
                                       {"closedHere", it->closedHere}};
    }
    return QString::fromUtf8(QJsonDocument(QJsonObject{{"version", 1}, {"radios", radios}})
                                 .toJson(QJsonDocument::Compact));
}

void RadioSetupMemory::fromJson(const QString& json)
{
    m_setups.clear();
    const QJsonObject radios = QJsonDocument::fromJson(json.toUtf8()).object().value("radios").toObject();
    for (auto it = radios.constBegin(); it != radios.constEnd(); ++it) {
        const QJsonObject radio = it.value().toObject();
        m_setups.insert(it.key(), {radio.value("workspace").toString(),
                                   radio.value("profile").toString(),
                                   radio.value("closedHere").toBool()});
    }
}

bool RadioBootWait::shouldRetry(const QString& family, const QString& pathKind, qint64 startedMs,
                                qint64 nowMs, const QString& reason)
{
    // Only an Icom on the network: it takes a while to answer after its power
    // comes on, and it is dialed directly instead of being discovered first.
    if (family != QLatin1String("icom") || pathKind == QLatin1String("smartlink")) {
        return false;
    }
    if (startedMs <= 0 || nowMs - startedMs >= kWindowMs) {
        return false;
    }
    // A wrong user name or password does not get better by waiting.
    return !reason.contains(QLatin1String("authentication"), Qt::CaseInsensitive)
        && !reason.contains(QLatin1String("password"), Qt::CaseInsensitive);
}

} // namespace AetherSDR
