#pragma once

#include <QString>

namespace AetherSDR::SpotModeResolver {

QString extractSpotModeFromComment(const QString& comment);

QString inferSpotModeFromBand(double rxFreqMhz);

QString mapSpotModeToRadioMode(const QString& spotMode, double rxFreqMhz);

// All-in-one: explicit mode → comment parse → band-plan inference → radio mode.
// Returns empty string if no radio mode could be determined.
QString resolveSpotRadioMode(const QString& explicitMode,
                             const QString& comment,
                             double rxFreqMhz);

// Whether a spot is a RADE digital voice station: any FreeDV Reporter spot, or
// one whose mode, or failing that comment, has the word RADE, RADEV2, RAD2 or
// FreeDV. A spot that names another mode is not.
bool isRadeSpot(const QString& source, const QString& explicitMode,
                const QString& comment);

} // namespace AetherSDR::SpotModeResolver
