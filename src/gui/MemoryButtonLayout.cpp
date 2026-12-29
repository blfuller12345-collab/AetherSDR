#include "MemoryButtonLayout.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtGlobal>

#include <cmath>

namespace AetherSDR {

namespace {
constexpr int kMinButtonWidth = 74;
constexpr double kSameFrequencyMhz = 0.0000005;

bool sameMemory(const MemoryButtonLayout::Button& button, const MemoryEntry& memory)
{
    return std::abs(button.freq - memory.freq) < kSameFrequencyMhz
        && button.name == memory.name.trimmed();
}
} // namespace

void MemoryButtonLayout::setButtons(const QString& radio, const Buttons& buttons)
{
    if (!radio.isEmpty()) { m_radios.insert(radio, buttons); }
}

int MemoryButtonLayout::find(const QString& radio, const Memories& memories, int index) const
{
    const Buttons list = buttons(radio);
    for (int i = 0; i < list.size(); ++i) {
        if (resolve(list[i], memories) == index) { return index < 0 ? -1 : i; }
    }
    return -1;
}

bool MemoryButtonLayout::setButton(const QString& radio, const Memories& memories, int index, bool on)
{
    const int at = find(radio, memories, index);
    if (radio.isEmpty() || on == (at >= 0)) { return false; }
    Buttons list = buttons(radio);
    if (!on) {
        list.removeAt(at);
    } else {
        // Buttons whose memory was deleted give up their place.
        list.removeIf([&memories](const Button& button) { return resolve(button, memories) < 0; });
        const auto it = memories.constFind(index);
        if (it == memories.cend() || list.size() >= kMaxButtons) { return false; }
        list.append({index, it->freq, it->name.trimmed(), {}});
    }
    m_radios.insert(radio, list);
    return true;
}

int MemoryButtonLayout::resolve(const Button& button, const Memories& memories)
{
    if (button.memory < 0) { return -1; }
    const auto stored = memories.constFind(button.memory);
    if (stored != memories.cend() && sameMemory(button, *stored)) { return button.memory; }
    for (auto it = memories.cbegin(); it != memories.cend(); ++it) {
        if (sameMemory(button, *it)) { return it.key(); }
    }
    // Same number, edited name or frequency: still the operator's choice.
    if (stored != memories.cend()
        && ((!button.name.isEmpty() && stored->name.trimmed() == button.name)
            || std::abs(stored->freq - button.freq) < kSameFrequencyMhz)) {
        return button.memory;
    }
    return -1;
}

bool MemoryButtonLayout::isTuned(const MemoryEntry& memory, const Tuned& tuned)
{
    if (std::abs(memory.freq - tuned.freq) >= kSameFrequencyMhz
        || (!memory.mode.isEmpty() && memory.mode.compare(tuned.mode, Qt::CaseInsensitive) != 0)) {
        return false;
    }
    if (!tuned.fm) { return true; }
    // Repeaters share output frequencies; the offset and access tone tell them apart.
    const auto plain = [](const QString& value, const char* none) {
        const QString text = value.trimmed().toLower();
        return text.isEmpty() || text == QLatin1String(none) ? QString() : text;
    };
    const QString direction = plain(memory.offsetDir, "simplex");
    if (direction != plain(tuned.offsetDir, "simplex")) { return false; }
    if (!direction.isEmpty() && memory.repeaterOffset != 0.0
        && std::abs(std::abs(memory.repeaterOffset) - std::abs(tuned.repeaterOffset)) > 0.0005) {
        return false;
    }
    // A radio may report a stored tone squelch as plain tone, so compare the
    // tone itself and only whether one is in use.
    const QString toneMode = plain(memory.toneMode, "off");
    const QString tunedToneMode = plain(tuned.toneMode, "off");
    if (toneMode.isEmpty() != tunedToneMode.isEmpty()) { return false; }
    const auto ctcss = [](const QString& mode) { return mode.startsWith(QLatin1String("ctcss")); };
    return !ctcss(toneMode) || !ctcss(tunedToneMode)
        || std::abs(memory.toneValue - tuned.toneValue) < 0.05;
}

QString MemoryButtonLayout::title(const Button& button, const MemoryEntry& memory)
{
    if (!button.label.isEmpty()) { return button.label; }
    const QString name = memory.name.trimmed();
    return name.isEmpty() ? QStringLiteral("M%1").arg(button.memory) : name;
}

QString MemoryButtonLayout::frequencyText(double mhz)
{
    // 146.520, and 144.2005 when the memory is between kilohertz steps.
    QString text = QString::number(mhz, 'f', 6);
    while (text.endsWith(QLatin1Char('0')) && text.section(QLatin1Char('.'), 1).size() > 3) {
        text.chop(1);
    }
    return text;
}

int MemoryButtonLayout::columnsFor(int width, int count)
{
    const int fit = qMax(1, width / kMinButtonWidth);
    if (count <= fit) { return qMax(1, count); }
    const int rows = (count + fit - 1) / fit;
    return (count + rows - 1) / rows;
}

QString MemoryButtonLayout::toJson() const
{
    QJsonObject radios;
    for (auto it = m_radios.cbegin(); it != m_radios.cend(); ++it) {
        QJsonArray list;
        for (const Button& button : *it) {
            list.append(QJsonObject{{"memory", button.memory}, {"freq", button.freq},
                                    {"name", button.name}, {"label", button.label}});
        }
        radios[it.key()] = list;
    }
    return QString::fromUtf8(QJsonDocument(QJsonObject{{"version", 1}, {"radios", radios}})
                                 .toJson(QJsonDocument::Compact));
}

void MemoryButtonLayout::fromJson(const QString& json)
{
    m_radios.clear();
    const QJsonObject radios = QJsonDocument::fromJson(json.toUtf8()).object().value("radios").toObject();
    for (auto it = radios.constBegin(); it != radios.constEnd(); ++it) {
        Buttons list;
        for (const QJsonValue& value : it.value().toArray()) {
            const QJsonObject o = value.toObject();
            list.append({o.value("memory").toInt(-1), o.value("freq").toDouble(),
                         o.value("name").toString(), o.value("label").toString()});
        }
        m_radios.insert(it.key(), list);
    }
}

} // namespace AetherSDR
