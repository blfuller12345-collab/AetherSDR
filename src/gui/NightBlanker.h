#pragma once

// View → Night Blanking (w5blf-custom): blacks out the main window during set
// night hours (America/Chicago), like the SOS dashboard. The radio link and
// audio are untouched; only the window is covered. Never blanks while
// transmitting or tuning. The schedule is published to SOS as JSON
// (toJson) so SOS blanks on the same hours.

#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimeZone>
#include <QTimer>

#include <functional>

class QWidget;

namespace AetherSDR {

struct NightBlankSchedule {
    bool enabled{true};
    int startHour{22};    // 0-23, local (America/Chicago)
    int endHour{5};       // 0-23; equal to startHour means never
    int wakeMinutes{30};  // 1-240
    qint64 changedAtMs{0};

    static NightBlankSchedule load();
    void save() const;
    QJsonObject toJson() const;
    QString label() const;  // "10 PM - 5 AM"
};

class NightBlanker : public QObject {
    Q_OBJECT

public:
    using TxActiveFn = std::function<bool()>;

    // window: the main window to cover. txActive: true while transmitting/tuning.
    NightBlanker(QWidget* window, TxActiveFn txActive);
    ~NightBlanker() override;

    const NightBlankSchedule& schedule() const { return m_schedule; }
    // Saves, stamps changedAtMs, re-checks and emits scheduleChanged().
    void setSchedule(NightBlankSchedule schedule);
    // Opens the settings dialog over parent.
    void editSchedule(QWidget* parent);

signals:
    void scheduleChanged(const NightBlankSchedule& schedule);

protected:
    bool eventFilter(QObject* obj, QEvent* event) override;

private:
    bool isNight() const;
    void check();
    void wake();
    void setBlanked(bool blanked);
    void fitOverlay();

    QWidget* m_window{nullptr};
    QPointer<QWidget> m_overlay;
    TxActiveFn m_txActive;
    QTimer m_timer;
    QTimeZone m_zone;
    NightBlankSchedule m_schedule;
    qint64 m_wokeUntilMs{0};
};

} // namespace AetherSDR
