#include "setupwindow.h"

#include "setupscreens.h"

#include <QCloseEvent>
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

SetupWindow::SetupWindow(SetupModel::Services services, QWidget *parent) : QDialog(parent), m_model(new SetupModel(std::move(services)))
{
    setWindowTitle(tr("Set up JeffDrive"));
    setWindowIcon(QIcon(QStringLiteral(":/app.png")));
    setSizeGripEnabled(false);

    // what a screen asks of the computer: the real thing, until a test says otherwise
    m_hooks.chooseSaveFile = [this](const QString &fileName) {
        return QFileDialog::getSaveFileName(this, tr("Save Recovery Key"), QDir::home().filePath(fileName), tr("Text files (*.txt)"), nullptr, QFileDialog::DontConfirmOverwrite);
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
        if (dialog.exec() != QDialog::Accepted) return false;
        QTextDocument doc;
        doc.setDefaultFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        doc.setPlainText(document);
        doc.print(&printer);
        return true;
    };
    m_hooks.copy = [](const QString &text) {
        QGuiApplication::clipboard()->setText(text);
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
    m_footers->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);   // (the links give way to the buttons, never the other way)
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

    setFixedSize(designSize());   // (the same window at every step: the design's)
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
    m_continue->setText(label);
    m_continue->setEnabled(done || m_model->canContinue());
}

void SetupWindow::stepChanged()
{
    refresh();
    m_pageList.at(int(m_model->step()))->focusFirst();
}

void SetupWindow::clearSecretBoxes()
{
    for (SetupPage *p : m_pageList) p->clearSecretBoxes();
}

void SetupWindow::requestCancel()
{
    if (m_model->step() == SetupStep::Done || m_model->cancelled()) {
        clearSecretBoxes();
        const bool wasDone = m_model->step() == SetupStep::Done;
        hide();
        if (wasDone && !m_doneSignalled) {
            m_doneSignalled = true;
            Q_EMIT doneClosed();
        }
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
    clearSecretBoxes();
    hide();
    Q_EMIT setupCancelled();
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
