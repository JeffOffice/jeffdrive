#pragma once
// The seven screens of the setup window. Each one only shows what SetupModel says (refresh() reads it) and passes on what the
// person does (a click or a typed character goes straight to a setter of the model). No rule, validation, sentence, or network
// call is here; the dialogs, the printer, and the clipboard are asked for through the window's hooks.

#include "setupwindow.h"

#include <QWidget>

class QBoxLayout;
class QLabel;

namespace jd {

class SetupPage : public QWidget {
    Q_OBJECT
public:
    SetupPage(SetupModel *model, SetupWindow::Hooks *hooks, QWidget *parent);
    virtual void refresh() = 0;
    virtual void clearSecretBoxes() {}
    // Puts the focus on this screen's first useful control; false when there is none yet (the window then focuses Continue).
    virtual bool focusFirst() { return false; }
    // After work that ended in a sentence: back to the box to fix.
    virtual void focusAfterError() { focusFirst(); }
    // What sits left of Back, Cancel, and Continue on this screen (a link or two; empty for none).
    QWidget *footer() const { return m_footer; }

Q_SIGNALS:
    void typed();   // the person typed in a box

protected:
    QLabel *makeTitle();
    QBoxLayout *body() const { return m_body; }
    SetupModel *m;
    SetupWindow::Hooks *hooks;

private:
    QBoxLayout *m_body;
    QWidget *m_footer;
};

// One screen for each step, in the model's order.
SetupPage *makeSetupPage(SetupStep step, SetupModel *model, SetupWindow::Hooks *hooks, QWidget *parent);

// The one sentence under the pages that says what stopped the person (the model's problem()), in the danger color.
QLabel *makeProblemLabel(QWidget *parent);

// The list of the seven steps down the left, with the one now, the ones done, and the ones to come.
class StepList : public QWidget {
    Q_OBJECT
public:
    explicit StepList(SetupModel *model, QWidget *parent = nullptr);
    QSize sizeHint() const override;
    void refresh();

protected:
    void paintEvent(QPaintEvent *event) override;
    void changeEvent(QEvent *event) override;

private:
    SetupModel *m;
};

} // namespace jd
