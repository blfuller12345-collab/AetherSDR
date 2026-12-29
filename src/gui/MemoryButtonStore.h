#pragma once

#include "MemoryButtonLayout.h"

#include <QObject>

namespace AetherSDR {

class RadioModel;

// The one copy of the memory-button choices, shared by the Memory window's
// Button column and the MEM applet, and kept in the settings.
class MemoryButtonStore : public QObject {
    Q_OBJECT
public:
    static MemoryButtonStore& instance();

    // Empty while no radio is connected: there is nothing to choose from.
    static QString keyFor(const RadioModel& model);

    const MemoryButtonLayout& layout() const { return m_layout; }
    bool isButton(const RadioModel& model, int index) const;
    bool setButton(const RadioModel& model, int index, bool on);
    void setButtons(const RadioModel& model, const MemoryButtonLayout::Buttons& buttons);

signals:
    void changed();

private:
    MemoryButtonStore();
    void save();
    MemoryButtonLayout m_layout;
};

} // namespace AetherSDR
