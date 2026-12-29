#pragma once

#include <QPointer>
#include <QTimer>
#include <QWidget>

class QGridLayout;
class QLabel;
class QPushButton;

namespace AetherSDR {

class RadioModel;
class SliceModel;

// MEM: a bank of buttons for the memories ticked in the Memory window's Button
// column. One click recalls the memory on the active slice. Wide, it is one row.
class MemoryButtonsApplet : public QWidget {
    Q_OBJECT
public:
    explicit MemoryButtonsApplet(QWidget* parent = nullptr);

    void setRadioModel(RadioModel* model);
    void setSlice(SliceModel* slice);
    QSize sizeHint() const override;

signals:
    void memoryActivated(int memoryIndex);
    void memoryWindowRequested();
    void statusMessage(const QString& text);

protected:
    void resizeEvent(QResizeEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;

private:
    struct Shown {
        int position;       // in the stored list
        int memory;
        QPushButton* button;
    };
    void showMenu(int shownIndex, const QPoint& globalPos);
    void saveCurrent();
    void renameButton(int shownIndex);
    void refresh();
    void updateActive();
    void arrange();

    QPointer<RadioModel> m_model;
    QPointer<SliceModel> m_slice;
    QGridLayout* m_grid{nullptr};
    QLabel* m_hint{nullptr};
    QList<QPushButton*> m_buttons;
    QList<Shown> m_shown;
    QTimer m_refreshTimer;
    int m_columns{0};
    int m_arrangedCount{-1};
};

} // namespace AetherSDR
