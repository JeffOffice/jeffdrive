#include "setupwindow.h"

#include "realhome.h"

#include "setupscreens.h"

#include <QAbstractButton>
#include <QCheckBox>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QKeyEvent>
#include <QLayout>
#include <QRadioButton>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QIcon>
#include <QLabel>
#include <QMessageBox>
#include <QPrintDialog>
#include <QPrinter>
#include <QPushButton>
#include <QStackedWidget>
#include <QTextDocument>
#include <QUrl>
#include <QVBoxLayout>
#include <QClipboard>

namespace jd {

bool printRecoveryKeyDocument(QPrinter &printer, const QString &document)
{
    if (!printer.isValid()) return false;
    printer.setDocName(QCoreApplication::translate("jd::SetupWindow", "Recovery key"));
    QTextDocument doc;
    doc.setDefaultFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    doc.setPlainText(document);
    doc.print(&printer);
    if (printer.printerState() == QPrinter::Error) return false;
    // a file the printer was to write (a PDF) that is not there means nothing was printed
    return printer.outputFileName().isEmpty() || QFileInfo::exists(printer.outputFileName());
}

SetupWindow::SetupWindow(SetupModel::Services services, QWidget *parent) : QDialog(parent), m_model(new SetupModel(std::move(services)))
{
    setWindowTitle(m_model->reenteringKeys() ? tr("Enter the Keys Again") : tr("Set Up JeffDrive"));
    setWindowIcon(QIcon(QStringLiteral(":/app.png")));
    setSizeGripEnabled(false);

    // what a screen asks of the computer: the real thing, until a test says otherwise
    m_hooks.chooseSaveFile = [this](const QString &fileName) {
        return QFileDialog::getSaveFileName(this, tr("Save Recovery Key"), QDir(jd::realHomeFolder()).filePath(fileName), tr("Text files (*.txt)"), nullptr, QFileDialog::DontConfirmOverwrite);
    };
    m_hooks.confirmReplace = [this](const QString &path) {
        QMessageBox box(QMessageBox::Question, tr("Replace File?"), tr("A file named %1 is already there. Replace it?").arg(QFileInfo(path).fileName()),
                        QMessageBox::Yes | QMessageBox::Cancel, this);
        box.button(QMessageBox::Yes)->setText(tr("Replace"));
        box.setDefaultButton(QMessageBox::Cancel);
        return box.exec() == QMessageBox::Yes;
    };
    m_hooks.print = [this](const QString &document) {
        QPrinter printer;
        QPrintDialog dialog(&printer, this);
        if (dialog.exec() != QDialog::Accepted) return false;   // (cancelled: not printed)
        return printRecoveryKeyDocument(printer, document);
    };
    m_hooks.copy = [this](const QString &text) {
        QGuiApplication::clipboard()->setText(text);
        m_clip.copied(text);   // it does not stay there
        return true;
    };
    m_hooks.chooseFolder = [this](const QString &start) { return QFileDialog::getExistingDirectory(this, tr("Choose Folder"), start); };
    m_hooks.openFolder = [](const QString &folder) { QDesktopServices::openUrl(QUrl::fromLocalFile(folder)); };

    auto *outer = new QHBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    m_steps = new StepList(m_model.get(), this);
    outer->addWidget(m_steps);
    auto *right = new QVBoxLayout;
    right->setContentsMargins(20, 20, 20, 20);
    right->setSpacing(16);
    outer->addLayout(right, 1);

    m_pages = new QStackedWidget(this);
    m_footers = new QStackedWidget(this);
    for (const SetupStep step : SetupModel::allSteps()) {
        SetupPage *page = makeSetupPage(step, m_model.get(), &m_hooks, m_pages);
        m_pages->addWidget(page);
        m_footers->addWidget(page->footer());
        m_pageList << page;
        connect(page, &SetupPage::typed, this, [this] { m_typed = true; });
    }
    right->addWidget(m_pages, 1);
    m_problem = makeProblemLabel(this);
    right->addWidget(m_problem);

    auto *buttons = new QHBoxLayout;
    buttons->setSpacing(8);
    m_back = new QPushButton(tr("Back"), this);
    m_back->setObjectName(QStringLiteral("back"));
    m_cancel = new QPushButton(tr("Cancel"), this);
    m_cancel->setObjectName(QStringLiteral("cancel"));
    m_continue = new QPushButton(this);
    m_continue->setObjectName(QStringLiteral("continue"));
    m_continue->setProperty("primary", true);
    m_back->setAutoDefault(false);
    m_cancel->setAutoDefault(false);
    m_continue->setAutoDefault(true);
    m_continue->setDefault(true);
    m_footers->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);   // (a link is never cut: the window grows to hold it and the buttons)
    buttons->addWidget(m_footers, 1, Qt::AlignVCenter);
    buttons->addWidget(m_back);
    buttons->addWidget(m_cancel);
    buttons->addWidget(m_continue);
    right->addLayout(buttons);

    connect(m_back, &QPushButton::clicked, this, [this] { m_model->back(); });
    connect(m_cancel, &QPushButton::clicked, this, [this] { requestCancel(); });
    connect(m_continue, &QPushButton::clicked, this, [this] {
        if (m_model->step() == SetupStep::Done) {
            requestCancel();   // (on the last page this only closes it)
            return;
        }
        m_model->next();
    });
    connect(m_model.get(), &SetupModel::changed, this, &SetupWindow::refresh);
    connect(m_model.get(), &SetupModel::stepChanged, this, [this] { stepChanged(); });
    connect(m_model.get(), &SetupModel::cancelledSetup, this, [this] {
        clearSecretBoxes();
        closeQuestion();
        m_clip.clearIfHolds();
    });

    for (QAbstractButton *b : findChildren<QAbstractButton *>())
        if (b != m_continue && !qobject_cast<QRadioButton *>(b) && !qobject_cast<QCheckBox *>(b)) b->installEventFilter(this);
    for (SetupPage *p : m_pageList) p->refresh();
    refresh();
    stepChanged();
}

SetupWindow::~SetupWindow() = default;

void SetupWindow::refresh()
{
    const SetupStep step = m_model->step();
    m_steps->refresh();
    const int at = int(step);
    if (m_pages->currentIndex() != at) {
        m_pages->setCurrentIndex(at);
        m_footers->setCurrentIndex(at);
    }
    m_pageList.at(at)->refresh();
    const QString problem = m_model->problem();
    m_problem->setText(problem);
    m_problem->setVisible(!problem.isEmpty());
    const bool done = step == SetupStep::Done;
    m_back->setVisible(!done);
    m_cancel->setVisible(!done);
    m_back->setEnabled(m_model->canGoBack());
    m_cancel->setEnabled(!m_model->cancelled());
    QString label = tr("Continue");
    if (step == SetupStep::Storage) label = tr("Test This Bucket");
    else if (step == SetupStep::Folder) label = tr("Finish");
    else if (done) label = tr("Close");
    if (m_model->continueFinishes()) label = tr("Finish");
    m_continue->setText(label);
    m_continue->setEnabled(done || m_model->canContinue());
    fitToLayout();
    // after work that ended in a sentence, the person is back at the box to fix; a test that has ended puts the focus where it goes on
    const bool busy = m_model->busy();
    if (m_wasBusy && !busy && !problem.isEmpty()) m_pageList.at(at)->focusAfterError();
    m_wasBusy = busy;
    if (m_wasTestDone != m_model->testDone()) {
        m_wasTestDone = m_model->testDone();
        if (m_wasTestDone && step == SetupStep::Test) focusPage();
    }
}

// The window is the design's size, and grows (never clips) when a page needs more room: longer words in another language, a larger font.
void SetupWindow::fitToLayout()
{
    if (!layout()) return;
    QSize want = designSize();
    QSize need = layout()->minimumSize();
    want = want.expandedTo(need);
    if (layout()->hasHeightForWidth()) want.setHeight(qMax(want.height(), layout()->minimumHeightForWidth(want.width())));
    if (want != size() || minimumSize() != want) setFixedSize(want);
}

bool SetupWindow::event(QEvent *event)
{
    const bool handled = QDialog::event(event);
    if (event->type() == QEvent::LayoutRequest && !m_fitting) {   // what a page needs changes as its words and the font change
        m_fitting = true;
        fitToLayout();
        m_fitting = false;
    }
    return handled;
}

void SetupWindow::focusPage()
{
    if (!m_pageList.at(int(m_model->step()))->focusFirst() && m_continue->isEnabled()) m_continue->setFocus();
}

// Enter does what the focused button does (the buttons are not the dialog's default, which would turn it into Continue); from a box, or
// from a choice, it reaches the dialog and goes on as Continue. A button that has the default (Continue) acts on Enter by itself.
bool SetupWindow::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::KeyPress) {
        auto *key = static_cast<QKeyEvent *>(event);
        auto *button = qobject_cast<QAbstractButton *>(watched);
        if (button && (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) && !(key->modifiers() & Qt::ControlModifier)) {
            if (button->isEnabled()) button->click();
            return true;
        }
    }
    return QDialog::eventFilter(watched, event);
}

void SetupWindow::stepChanged()
{
    const SetupStep step = m_model->step();
    if (m_lastStep == SetupStep::RecoveryKey && step != SetupStep::RecoveryKey) m_pageList.at(int(SetupStep::RecoveryKey))->clearSecretBoxes();   // (the key is not left in a page nobody sees)
    m_lastStep = step;
    if (step == SetupStep::Done) {   // the drive exists: nothing secret stays in any page, or on the clipboard, or under a question
        clearSecretBoxes();
        closeQuestion();
        m_clip.clearIfHolds();
    }
    refresh();
    focusPage();
}

void SetupWindow::closeQuestion()
{
    if (m_confirm && m_confirm->isVisible()) m_confirm->done(QMessageBox::Cancel);   // (the answer to a question that is not true any more)
}

void SetupWindow::clearSecretBoxes()
{
    for (SetupPage *p : m_pageList) p->clearSecretBoxes();
}

void SetupWindow::closeFinished()
{
    clearSecretBoxes();
    m_clip.clearIfHolds();
    hide();
    if (!m_doneSignalled) {
        m_doneSignalled = true;
        Q_EMIT doneClosed();
    }
}

void SetupWindow::requestCancel()
{
    if (m_model->step() == SetupStep::Done) {
        closeFinished();
        return;
    }
    if (m_model->cancelled()) {
        clearSecretBoxes();
        hide();
        return;
    }
    if (m_typed) askBeforeCancelling();
    else endSetup();
}

void SetupWindow::askBeforeCancelling()
{
    if (!m_confirm) {
        m_confirm = new QMessageBox(QMessageBox::Question, tr("Stop Setting Up JeffDrive?"),
                                    tr("Nothing has been saved yet, and what you typed will be forgotten."), QMessageBox::Yes | QMessageBox::Cancel, this);
        m_confirm->setObjectName(QStringLiteral("confirmCancel"));
        m_confirm->button(QMessageBox::Yes)->setText(tr("Stop Setup"));
        m_confirm->button(QMessageBox::Cancel)->setText(tr("Keep Going"));
        m_confirm->setDefaultButton(QMessageBox::Cancel);
        m_confirm->setEscapeButton(QMessageBox::Cancel);
        m_confirm->setWindowModality(Qt::WindowModal);
        connect(m_confirm, &QMessageBox::finished, this, [this](int result) {
            if (result == QMessageBox::Yes) endSetup();
        });
    }
    if (!m_confirm->isVisible()) m_confirm->open();
}

void SetupWindow::endSetup()
{
    m_model->cancel();   // takes back anything a finish had started, and waits for it
    // What happened is what the model says: a setup that completed meanwhile is not cancelled (and its drive is running)
    if (m_model->cancelled()) {
        clearSecretBoxes();
        m_clip.clearIfHolds();
        hide();
        Q_EMIT setupCancelled();
    } else if (m_model->step() == SetupStep::Done) {
        closeFinished();
    }   // else it is completing: the last page comes in a moment
}

void SetupWindow::reject()
{
    requestCancel();
}

void SetupWindow::closeEvent(QCloseEvent *event)
{
    if (m_model->step() == SetupStep::Done || m_model->cancelled()) {
        event->accept();
        requestCancel();
        return;
    }
    event->ignore();
    requestCancel();
}

void SetupWindow::hideEvent(QHideEvent *event)
{
    QDialog::hideEvent(event);
    if (!event->spontaneous()) clearSecretBoxes();   // what was typed in a secret box does not stay in the window
}

} // namespace jd
