#ifndef VFD_TREE_WIDGET_H
#define VFD_TREE_WIDGET_H

#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QTreeWidget>

namespace Raw2HDManager {

class MainWindow;

class VfdTreeWidget : public QTreeWidget {
    Q_OBJECT

public:
    explicit VfdTreeWidget(MainWindow* parent = nullptr);
    ~VfdTreeWidget() override = default;

    void renameLabelDialog(int idx);

protected:
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private Q_SLOTS:
    void showContextMenu(const QPoint& pos);

private:
    MainWindow* m_mainWindow = nullptr;
};

} // namespace Raw2HDManager

#endif // VFD_TREE_WIDGET_H
