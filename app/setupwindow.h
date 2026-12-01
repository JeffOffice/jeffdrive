#pragma once
// The setup window: one window, the seven steps of SetupModel down the left, one screen at a time on the right, and Back, Cancel,
// and Continue under it. It holds no rule: every sentence, every "may I go on," and every piece of work is the model's; the
// screens (setupscreens.h) only show what the model says and pass on what the person does.

#include "setupmodel.h"

#include <QDialog>
#include <functional>
#include <memory>

class QLabel;
class QMessageBox;
class QPushButton;
class QStackedWidget;

namespace jd {

class SetupPage;
class StepList;

class SetupWindow : public QDialog {
    Q_OBJECT
public:
    // What the screens ask the computer for. The defaults are the real ones (file dialogs, the printer, the clipboard, the file
    // manager); a test gives its own, so nothing real is touched.
    struct Hooks {
        std::function<QString(const QString &fileName)> chooseSaveFile;       // a path, or "" for none
        std::function<bool(const QString &path)> confirmReplace;              // "a file is there: replace it?"
        std::function<bool(const QString &document)> print;                   // true when it was printed
        std::function<bool(const QString &text)> copy;                        // true when it was copied
        std::function<QString(const QString &startFolder)> chooseFolder;      // a folder, or "" for none
        std::function<void(const QString &folder)> openFolder;
    };

    static QSize designSize() { return QSize(600, 540); }
    explicit SetupWindow(SetupModel::Services services, QWidget *parent = nullptr);
    ~SetupWindow() override;

    SetupModel *model() const { return m_model.get(); }
    Hooks &hooks() { return m_hooks; }
    // Anything typed into a box since the window opened (what Cancel asks about).
    bool typedAnything() const { return m_typed; }
    // Cancel, Esc, and the close box: asks first when something was typed; otherwise ends the setup at once.
    void requestCancel();

Q_SIGNALS:
    void setupCancelled();      // the setup ended with no drive made
    void doneClosed();          // the person closed the last page, after the drive was made

protected:
    void closeEvent(QCloseEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void reject() override;

private:
    void refresh();
    void stepChanged();
    void clearSecretBoxes();
    void askBeforeCancelling();
    void endSetup();

    std::unique_ptr<SetupModel> m_model;
    Hooks m_hooks;
    bool m_typed = false, m_doneSignalled = false;
    QMessageBox *m_confirm = nullptr;
    StepList *m_steps = nullptr;
    QStackedWidget *m_pages = nullptr, *m_footers = nullptr;
    QLabel *m_problem = nullptr;
    QPushButton *m_back = nullptr, *m_cancel = nullptr, *m_continue = nullptr;
    QList<SetupPage *> m_pageList;
};

} // namespace jd
