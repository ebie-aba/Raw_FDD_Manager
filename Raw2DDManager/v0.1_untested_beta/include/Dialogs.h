#ifndef DIALOGS_H
#define DIALOGS_H

#include <QComboBox>
#include <QDialog>
#include <QPushButton>
#include <QSpinBox>
#include <string>
#include <utility>

namespace Raw2DDManager {

class MainWindow;

class SlotRestoreOptionDialog : public QDialog {
    Q_OBJECT

public:
    explicit SlotRestoreOptionDialog(QWidget* parent, int file_count, int default_slot, int max_slot,
                                     const std::string& fixed_mode = "OVERWRITE");
    ~SlotRestoreOptionDialog() override = default;

    std::pair<int, std::string> getValues() const;

private:
    QSpinBox* m_spinStartSlot = nullptr;
    std::string m_fixedMode;
};

class BatchCloneContinueDialog : public QDialog {
    Q_OBJECT

public:
    explicit BatchCloneContinueDialog(MainWindow* parent, int completed_count, bool ejected_ok = true);
    ~BatchCloneContinueDialog() override = default;

    std::string actionResult() const { return m_actionResult; }
    std::string selectedTargetDrive() const { return m_selectedTargetDrive; }

private Q_SLOTS:
    void onRefreshDrivesClicked();
    void onNextClicked();
    void onFinishClicked();

private:
    void populateFromMain();

    MainWindow* m_mainWindow = nullptr;
    std::string m_actionResult = "FINISH";
    std::string m_selectedTargetDrive;

    QComboBox* m_comboNextDrive = nullptr;
    QPushButton* m_btnRefresh = nullptr;
    QPushButton* m_btnNext = nullptr;
    QPushButton* m_btnFinish = nullptr;
};


class TermsOfUseDialog : public QDialog {
    Q_OBJECT

public:
    explicit TermsOfUseDialog(QWidget* parent = nullptr, bool require_agreement = false);
    ~TermsOfUseDialog() override = default;

    static bool ensureAcceptedOnStartup(QWidget* parent = nullptr);
};

} // namespace Raw2DDManager

#endif // DIALOGS_H
