#pragma once

#include "models/MemoryEntry.h"

#include <QHash>
#include <QList>
#include <QMap>
#include <QString>

namespace AetherSDR {

// Which of a radio's memories are memory buttons, and in what order. Each radio
// has its own. A button points at a memory; it stores no tuning data itself.
class MemoryButtonLayout {
public:
    static constexpr int kMaxButtons = 28;

    struct Button {
        int memory{-1};
        double freq{0.0};       // with the name, finds the memory if its number changed
        QString name;
        QString label;          // the operator's own text; empty shows the memory's name
        bool operator==(const Button&) const = default;
    };
    using Buttons = QList<Button>;
    using Memories = QMap<int, MemoryEntry>;

    Buttons buttons(const QString& radio) const { return m_radios.value(radio); }
    void setButtons(const QString& radio, const Buttons& buttons);

    // Position of this memory's button, or -1 when it is not one.
    int find(const QString& radio, const Memories& memories, int index) const;
    // False when nothing changed: already so, unknown memory, or the bank is full.
    bool setButton(const QString& radio, const Memories& memories, int index, bool on);

    // The memory a button stands for, or -1 when it no longer exists.
    static int resolve(const Button& button, const Memories& memories);
    // Whether the slice is on this memory, so its button is lit.
    struct Tuned {
        double freq{0.0};
        QString mode;
        bool fm{false};
        QString offsetDir;
        double repeaterOffset{0.0};
        QString toneMode;
        double toneValue{0.0};
    };
    static bool isTuned(const MemoryEntry& memory, const Tuned& tuned);
    static QString title(const Button& button, const MemoryEntry& memory);
    static QString frequencyText(double mhz);
    // Buttons per row: one straight row when they fit, else even rows.
    static int columnsFor(int width, int count);

    QString toJson() const;
    void fromJson(const QString& json);

private:
    QHash<QString, Buttons> m_radios;
};

} // namespace AetherSDR
