#include "MemoryButtonStore.h"

#include "core/AppSettings.h"
#include "models/RadioModel.h"

namespace AetherSDR {

namespace {
constexpr auto kSettingsKey = "MemoryButtons";
} // namespace

MemoryButtonStore& MemoryButtonStore::instance()
{
    static MemoryButtonStore store;
    return store;
}

MemoryButtonStore::MemoryButtonStore()
{
    m_layout.fromJson(AppSettings::instance().value(kSettingsKey).toString());
}

QString MemoryButtonStore::keyFor(const RadioModel& model)
{
    return model.isConnected() ? model.family() + QLatin1Char(':') + model.serial() : QString();
}

bool MemoryButtonStore::isButton(const RadioModel& model, int index) const
{
    return m_layout.find(keyFor(model), model.memories(), index) >= 0;
}

bool MemoryButtonStore::setButton(const RadioModel& model, int index, bool on)
{
    if (!m_layout.setButton(keyFor(model), model.memories(), index, on)) { return false; }
    save();
    return true;
}

void MemoryButtonStore::setButtons(const RadioModel& model, const MemoryButtonLayout::Buttons& buttons)
{
    if (keyFor(model).isEmpty()) { return; }
    m_layout.setButtons(keyFor(model), buttons);
    save();
}

void MemoryButtonStore::save()
{
    AppSettings::instance().setValue(kSettingsKey, m_layout.toJson());
    AppSettings::instance().save();
    emit changed();
}

} // namespace AetherSDR
