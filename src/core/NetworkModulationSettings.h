#pragma once

#include "core/RadioSettingsScope.h"

#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>

#include <optional>

namespace AetherSDR {

// Per-radio preferences for LAN/WLAN modulation input routing (#7658): the
// opt-out from automatic routing (default on) and the operator's microphone
// choice. Never stores radio registers.
struct NetworkModulationSettings {
    static constexpr int kSchemaVersion = 1;
    static constexpr const char* kFeatureName = "ModulationRouting";
    static constexpr const char* kFieldAutoSelect = "autoSelectNetworkInput";
    static constexpr const char* kFieldRadioMic = "radioMicForVoice";

    [[nodiscard]] static bool autoSelectEnabled(const RadioSettingsScope& scope)
    {
        if (!scope.isValid()) {
            return true;
        }
        int version = 0;
        const QJsonObject doc = scope.feature(QLatin1String(kFeatureName), &version);
        if (doc.isEmpty() || version > kSchemaVersion) {
            return true;
        }
        return doc.value(QLatin1String(kFieldAutoSelect)).toBool(true);
    }

    // Voice from the radio's own microphone also while PC Audio is on. Empty
    // until the operator picks a mic source.
    [[nodiscard]] static std::optional<bool> radioMicForVoice(const RadioSettingsScope& scope)
    {
        if (!scope.isValid()) {
            return std::nullopt;
        }
        int version = 0;
        const QJsonValue value = scope.feature(QLatin1String(kFeatureName), &version)
                                     .value(QLatin1String(kFieldRadioMic));
        if (version > kSchemaVersion || !value.isBool()) {
            return std::nullopt;
        }
        return value.toBool();
    }

    [[nodiscard]] static bool setRadioMicForVoice(const RadioSettingsScope& scope, bool radioMic)
    {
        return setField(scope, kFieldRadioMic, radioMic);
    }

    [[nodiscard]] static bool setAutoSelectEnabled(const RadioSettingsScope& scope, bool enabled)
    {
        return setField(scope, kFieldAutoSelect, enabled);
    }

private:
    [[nodiscard]] static bool setField(const RadioSettingsScope& scope, const char* field, bool value)
    {
        if (!scope.isValid() || !scope.hasRadioIdentity()) {
            return false;
        }
        int version = 0;
        AppSettings::FeatureReadStatus status = AppSettings::FeatureReadStatus::Missing;
        QJsonObject doc = scope.featureExact(QLatin1String(kFeatureName), &version, &status);
        if (version > kSchemaVersion
            || status == AppSettings::FeatureReadStatus::Corrupt
            || status == AppSettings::FeatureReadStatus::Unavailable) {
            return false;
        }
        doc.insert(QLatin1String(field), value);
        return scope.setFeature(QLatin1String(kFeatureName), kSchemaVersion, doc);
    }
};

} // namespace AetherSDR
