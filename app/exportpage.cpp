#include "exportpage.h"

#include "pagekit.h"

#include "app/icons.h"
#include "app/plaintext.h"

#include <QCheckBox>
#include <QCoreApplication>
#include <QDateEdit>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QStackedWidget>
#include <QUrl>
#include <QVBoxLayout>

namespace jd {

namespace {

QString say(const char *text) { return QCoreApplication::translate("jd::ExportPage", text); }

QPushButton *makeButton(QWidget *parent, const char *name, const QString &text, const QString &accessible, bool primary = false)
{
    auto *b = new QPushButton(text, parent);
    b->setObjectName(QLatin1String(name));
    b->setAccessibleName(accessible);
    b->setAutoDefault(false);
    if (primary) b->setProperty("primary", true);
    return b;
}

QString filesExported(quint64 n, const QLocale &locale)
{
    return n == 1 ? say("%1 file exported.").arg(locale.toString(n)) : say("%1 files exported.").arg(locale.toString(n));
}

}   // namespace

ExportPage::ExportPage(QWidget *parent) : QWidget(parent)
{
    onWindowColor(this);
    auto *v = new QVBoxLayout(this);
    v->setContentsMargins(32, 28, 32, 28);
    v->setSpacing(10);
    v->addWidget(titleLabel(say("Export"), this, 20));
    m_steps = new QStackedWidget(this);
    v->addWidget(m_steps, 1);

    // 1: the form
    auto *form = new QWidget(m_steps);
    auto *fv = new QVBoxLayout(form);
    fv->setContentsMargins(0, 0, 0, 0);
    fv->setSpacing(10);
    auto *intro = plainLabel(say("Export writes your files as an ordinary folder that any program can open."), form, "exportIntro");
    addMuted(intro);
    fv->addWidget(intro);

    fv->addWidget(sectionHeading(say("What to export"), form, "whatHeading"));
    auto *what = new Card(form);
    auto *wv = new QVBoxLayout(what);
    wv->setContentsMargins(14, 12, 14, 12);
    wv->setSpacing(8);
    m_whole = new QRadioButton(say("Whole drive as it is now"), what);
    m_whole->setObjectName(QStringLiteral("wholeDrive"));
    m_whole->setChecked(true);
    m_asOf = new QRadioButton(say("Whole drive as it was on a day"), what);
    m_asOf->setObjectName(QStringLiteral("asOfDay"));
    m_day = new QDateEdit(what);
    m_day->setObjectName(QStringLiteral("dayPicker"));
    m_day->setCalendarPopup(true);
    m_day->setDisplayFormat(QStringLiteral("MMMM d, yyyy"));
    m_day->setAccessibleName(say("Day to export"));
    m_day->setMinimumDate(QDate(2000, 1, 1));
    m_day->setMinimumWidth(m_day->fontMetrics().horizontalAdvance(QStringLiteral("September 30, 2026")) + 56);
    auto *endOfDay = plainLabel(say("at the end of that day"), what, "endOfDay");
    endOfDay->setWordWrap(false);
    addMuted(endOfDay);
    auto *dayRow = new QHBoxLayout;
    dayRow->setContentsMargins(24, 0, 0, 0);
    dayRow->setSpacing(10);
    dayRow->addWidget(m_day);
    dayRow->addWidget(endOfDay);
    dayRow->addStretch(1);
    m_onlyBox = new QCheckBox(say("Only this folder"), what);
    m_onlyBox->setObjectName(QStringLiteral("onlyFolder"));
    m_onlyChoose = makeButton(what, "onlyFolderChoose", say("Choose Folder…"), say("Choose the folder of the drive to export"));
    m_onlyPath = new ElidedLabel(what);
    m_onlyPath->setObjectName(QStringLiteral("onlyFolderPath"));
    auto *onlyRow = new QHBoxLayout;
    onlyRow->setContentsMargins(24, 0, 0, 0);
    onlyRow->setSpacing(10);
    onlyRow->addWidget(m_onlyChoose);
    onlyRow->addWidget(m_onlyPath, 1);
    m_onlyProblem = plainLabel(QString(), what, "onlyFolderProblem");
    m_onlyProblem->hide();
    addDanger(m_onlyProblem);
    wv->addWidget(m_whole);
    wv->addWidget(m_asOf);
    wv->addLayout(dayRow);
    wv->addSpacing(4);
    wv->addWidget(m_onlyBox);
    wv->addLayout(onlyRow);
    wv->addWidget(m_onlyProblem);
    fv->addWidget(what);

    fv->addWidget(sectionHeading(say("Where to"), form, "whereHeading"));
    auto *where = new Card(form);
    auto *wh = new QVBoxLayout(where);
    wh->setContentsMargins(14, 12, 14, 12);
    wh->setSpacing(8);
    m_choose = makeButton(where, "chooseDestination", say("Choose Folder…"), say("Choose the folder to export to"));
    m_destPath = new ElidedLabel(where);
    m_destPath->setObjectName(QStringLiteral("destinationPath"));
    auto *destRow = new QHBoxLayout;
    destRow->setSpacing(10);
    destRow->addWidget(m_choose);
    destRow->addWidget(m_destPath, 1);
    m_rule = plainLabel(say("Choose an empty folder outside your JeffDrive folder."), where, "destinationRule");
    addMuted(m_rule);
    m_problem = plainLabel(QString(), where, "destinationProblem");
    m_problem->hide();
    addDanger(m_problem);
    m_resume = plainLabel(say("This folder already holds an export. If it was stopped, JeffDrive will finish it."), where, "resumeNote");
    m_resume->hide();
    wh->addLayout(destRow);
    wh->addWidget(m_rule);
    wh->addWidget(m_problem);
    wh->addWidget(m_resume);
    fv->addWidget(where);

    auto *buttons = new QHBoxLayout;
    m_export = makeButton(form, "exportButton", say("Export"), say("Export"), true);
    buttons->addWidget(m_export);
    buttons->addStretch(1);
    fv->addLayout(buttons);
    fv->addStretch(1);
    m_steps->addWidget(form);

    // 2: progress
    auto *run = new QWidget(m_steps);
    auto *rv = new QVBoxLayout(run);
    rv->setContentsMargins(0, 0, 0, 0);
    rv->setSpacing(10);
    m_progressCard = new Card(run);
    auto *pv = new QVBoxLayout(m_progressCard);
    pv->setContentsMargins(14, 12, 14, 12);
    pv->setSpacing(6);
    m_headline = plainLabel(say("Exporting…"), m_progressCard, "exportHeadline");
    QFont f = m_headline->font();
    f.setWeight(QFont::DemiBold);
    m_headline->setFont(f);
    m_bar = new QProgressBar(m_progressCard);
    m_bar->setObjectName(QStringLiteral("exportProgress"));
    m_bar->setTextVisible(false);
    m_bar->setFixedHeight(8);
    m_bar->setRange(0, 0);
    m_current = new ElidedLabel(m_progressCard);
    m_current->setObjectName(QStringLiteral("exportCurrent"));
    m_cancel = makeButton(m_progressCard, "cancelExport", say("Cancel"), say("Cancel the export"));
    auto *cb = new QHBoxLayout;
    cb->addStretch(1);
    cb->addWidget(m_cancel);
    pv->addWidget(m_headline);
    pv->addWidget(m_bar);
    pv->addWidget(m_current);
    pv->addLayout(cb);
    rv->addWidget(m_progressCard);
    rv->addStretch(1);
    m_steps->addWidget(run);

    // 3: how it ended
    auto *fin = new QWidget(m_steps);
    auto *nv = new QVBoxLayout(fin);
    nv->setContentsMargins(0, 0, 0, 0);
    nv->setSpacing(10);
    m_finishCard = new Card(fin);
    auto *cv = new QVBoxLayout(m_finishCard);
    cv->setContentsMargins(14, 12, 14, 12);
    cv->setSpacing(6);
    m_finishHeadline = plainLabel(QString(), m_finishCard, "finishHeadline");
    m_finishHeadline->setFont(f);
    m_written = plainLabel(QString(), m_finishCard, "finishWritten");
    m_already = plainLabel(QString(), m_finishCard, "finishAlready");
    m_where = new ElidedLabel(m_finishCard);
    m_where->setObjectName(QStringLiteral("finishWhere"));
    setColor(m_where, jp::uiMuted());
    m_stop = plainLabel(QString(), m_finishCard, "stopReason");
    m_warning = plainLabel(QString(), m_finishCard, "incompleteWarning");
    QFont bold = m_warning->font();
    bold.setWeight(QFont::DemiBold);
    m_warning->setFont(bold);
    addDanger(m_warning);
    m_failHead = plainLabel(QString(), m_finishCard, "failedHead");
    m_failures = new QPlainTextEdit(m_finishCard);
    m_failures->setObjectName(QStringLiteral("failureList"));
    m_failures->setReadOnly(true);
    m_failures->setAccessibleName(say("Files that could not be exported"));
    m_failures->setMinimumHeight(120);
    m_failures->setMaximumHeight(200);
    m_retry = plainLabel(QString(), m_finishCard, "retryNote");
    auto *fb = new QHBoxLayout;
    fb->addStretch(1);
    m_open = makeButton(m_finishCard, "openFolder", say("Open Folder"), say("Open the exported folder"));
    m_done = makeButton(m_finishCard, "doneExport", say("Done"), say("Done"), true);
    fb->addWidget(m_open);
    fb->addWidget(m_done);
    for (QWidget *w : {static_cast<QWidget *>(m_finishHeadline), static_cast<QWidget *>(m_written), static_cast<QWidget *>(m_already), static_cast<QWidget *>(m_where), static_cast<QWidget *>(m_stop),
                       static_cast<QWidget *>(m_warning), static_cast<QWidget *>(m_failHead), static_cast<QWidget *>(m_failures), static_cast<QWidget *>(m_retry)})
        cv->addWidget(w);
    cv->addLayout(fb);
    nv->addWidget(m_finishCard);
    nv->addStretch(1);
    m_steps->addWidget(fin);

    connect(m_choose, &QPushButton::clicked, this, [this] { pickDestination(); });
    connect(m_onlyChoose, &QPushButton::clicked, this, [this] { pickOnlyFolder(); });
    connect(m_export, &QPushButton::clicked, this, [this] { startExport(); });
    connect(m_cancel, &QPushButton::clicked, this, [this] {
        if (m_model) m_model->cancel();
        m_cancel->setEnabled(false);   // (it stops at the end of the round it is in)
        m_headline->setText(say("Stopping…"));
    });
    connect(m_open, &QPushButton::clicked, this, [this] {
        if (openFolder) openFolder(m_destination);
        else QDesktopServices::openUrl(QUrl::fromLocalFile(m_destination));
    });
    connect(m_done, &QPushButton::clicked, this, [this] { showForm(); });
    connect(m_whole, &QRadioButton::toggled, this, [this] { syncForm(); });
    connect(m_asOf, &QRadioButton::toggled, this, [this] { syncForm(); });
    connect(m_onlyBox, &QCheckBox::toggled, this, [this] { syncForm(); });
    m_built = true;
    syncDayRange();
    syncForm();
}

void ExportPage::addMuted(QLabel *l)
{
    setColor(l, jp::uiMuted());
    m_muted << l;
}

void ExportPage::addDanger(QLabel *l)
{
    setColor(l, jp::uiDanger());
    m_danger << l;
}

void ExportPage::changeEvent(QEvent *e)
{
    QWidget::changeEvent(e);
    if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::PaletteChange) {
        if (m_applying || !m_built) return;   // (or still being built)
        m_applying = true;
        onWindowColor(this);
        for (QLabel *l : m_muted) setColor(l, jp::uiMuted());
        for (QLabel *l : m_danger) setColor(l, jp::uiDanger());
        setColor(m_where, jp::uiMuted());
        m_applying = false;
    }
}

void ExportPage::setModel(ExportModel *model)
{
    if (m_model) disconnect(m_model, nullptr, this, nullptr);
    m_model = model;
    if (model) {
        connect(model, &ExportModel::started, this, [this] { showRunning(); });
        connect(model, &ExportModel::totals, this, [this](quint64 f, quint64 b) { onTotals(f, b); });
        connect(model, &ExportModel::progress, this, [this](const ExportProgress &p) { onProgress(p); });
        connect(model, &ExportModel::finished, this, [this](const ExportSummary &s) {
            if (step() == Step::Running) showSummary(s);
        });
        connect(model, &ExportModel::refused, this, [this](const QString &r) { onRefused(r); });
        if (model->running()) showRunning();   // (this page was made while an export was running)
    }
    syncDayRange();
    syncForm();
}

void ExportPage::setDriveFolder(const QString &folder)
{
    m_driveFolder = QDir::cleanPath(folder);
    syncForm();
}

void ExportPage::setToday(const QDate &today)
{
    m_today = today;
    syncDayRange();
}

void ExportPage::syncDayRange()
{
    QDate last = m_today.isValid() ? m_today.addDays(-1) : m_model ? m_model->latestDay() : QDate::currentDate().addDays(-1);
    m_day->setMaximumDate(last);
    if (!m_day->date().isValid() || m_day->date() > last || m_day->date() == m_day->minimumDate()) m_day->setDate(last);
}

ExportPage::Step ExportPage::step() const { return static_cast<Step>(m_steps->currentIndex()); }

void ExportPage::syncForm()
{
    if (!m_built) return;
    m_day->setEnabled(m_asOf->isChecked());
    const bool only = m_onlyBox->isChecked();
    m_onlyChoose->setEnabled(only);
    m_onlyPath->setFullText(m_only);
    if (!only) m_onlyProblem->hide();
    if (m_destination.isEmpty()) m_destPath->setFullText(say("No folder chosen"));
    else m_destPath->setFullText(m_destination);
    const bool busy = m_model && m_model->running();
    m_export->setEnabled(!m_destination.isEmpty() && (!only || !m_only.isEmpty()) && !busy);
}

void ExportPage::pickDestination()
{
    const QString path = chooseDestination ? chooseDestination() : QFileDialog::getExistingDirectory(this, say("Choose the folder to export to"), m_destination);
    if (path.isEmpty()) return;
    setDestination(QDir::cleanPath(path));
}

void ExportPage::setDestination(const QString &path)
{
    m_destination = path;
    m_problem->hide();
    m_resume->setVisible(ExportModel::holdsExport(path));
    syncForm();
}

void ExportPage::pickOnlyFolder()
{
    const QString path = chooseOnlyFolder ? chooseOnlyFolder() : QFileDialog::getExistingDirectory(this, say("Choose a folder of the drive"), m_driveFolder);
    if (path.isEmpty()) return;
    const QString clean = QDir::cleanPath(path);
    const QString prefix = m_driveFolder + QLatin1Char('/');
    if (m_driveFolder.isEmpty() || !clean.startsWith(prefix, Qt::CaseSensitive) || clean.size() == prefix.size()) {
        m_onlyProblem->setText(say("Choose a folder inside your JeffDrive folder."));
        m_onlyProblem->show();
        m_only.clear();
    } else {
        m_onlyProblem->hide();
        m_only = clean.mid(prefix.size());
    }
    syncForm();
}

void ExportPage::startExport()
{
    m_problem->hide();
    const QDate day = m_asOf->isChecked() ? m_day->date() : QDate();
    const QString folder = m_onlyBox->isChecked() ? m_only : QString();
    if (!m_model) {
        onRefused(say("JeffDrive is not connected to a drive, so there is nothing to export."));
        return;
    }
    const Started s = m_model->start(m_destination, day, folder);
    if (!s.ok) onRefused(s.reason);
}

void ExportPage::showRunning()
{
    m_bar->setRange(0, 0);
    m_headline->setText(say("Exporting…"));
    m_current->setFullText(QString());
    m_current->hide();
    m_cancel->setEnabled(true);
    m_steps->setCurrentIndex(int(Step::Running));
    syncForm();
}

void ExportPage::onTotals(quint64 files, quint64 bytes)
{
    Q_UNUSED(bytes);
    ExportProgress p;
    p.filesTotal = files;
    onProgress(p);
}

void ExportPage::onProgress(const ExportProgress &p)
{
    if (step() != Step::Running) return;
    if (p.filesTotal > 0) {
        const QLocale locale;
        const QString done = locale.toString(p.filesDone), total = locale.toString(p.filesTotal);
        if (m_cancel->isEnabled())
            m_headline->setText(p.filesTotal == 1 ? say("%1 of %2 file exported").arg(done, total) : say("%1 of %2 files exported").arg(done, total));
        m_bar->setRange(0, int(qMin<quint64>(p.filesTotal, 1000000)));
        m_bar->setValue(int(qMin<quint64>(p.filesDone, 1000000)));
    }
    if (!p.current.isEmpty() && m_cancel->isEnabled()) {
        m_current->setFullText(say("Exporting: %1").arg(p.current));
        m_current->show();
    }
}

void ExportPage::onRefused(const QString &reason)
{
    showForm();
    m_problem->setText(reason);
    m_problem->show();
}

void ExportPage::showForm()
{
    m_steps->setCurrentIndex(int(Step::Form));
    syncForm();
}

void ExportPage::showSummary(const ExportSummary &s)
{
    const QLocale locale;
    QString head = say("Export finished.");
    if (!s.stopReason.isEmpty()) head = say("Export could not finish.");
    else if (s.cancelled) head = say("Export stopped.");
    else if (s.failed > 0) head = say("Export finished, but some files could not be exported.");
    else if (s.incomplete) head = say("Export finished, but it may be missing files.");
    m_finishCard->setDanger(!s.stopReason.isEmpty() || s.failed > 0 || s.incomplete);
    m_finishHeadline->setText(head);

    const bool nothing = s.written == 0 && s.alreadyThere == 0 && s.failed == 0;
    m_written->setText(nothing ? say("There were no files to export.") : s.written == 0 ? say("No files were written.") : filesExported(s.written, locale));
    m_written->setVisible(true);
    m_already->setText(s.alreadyThere == 1 ? say("1 file was already there.") : say("%1 files were already there.").arg(locale.toString(s.alreadyThere)));
    m_already->setVisible(s.alreadyThere > 0);

    m_where->setFullText(say("In the folder %1").arg(m_destination));
    m_where->setVisible(!m_destination.isEmpty() && s.written + s.alreadyThere > 0);

    m_stop->setText(s.stopReason);
    m_stop->setVisible(!s.stopReason.isEmpty());
    m_warning->setText(say("This export may be missing files. %1").arg(s.incompleteReason));
    m_warning->setVisible(s.incomplete);

    QStringList lines;
    for (int i = 0; i < s.failedPaths.size(); ++i) lines << say("%1: %2").arg(s.failedPaths.at(i), i < s.failedReasons.size() ? s.failedReasons.at(i) : QString());
    m_failures->setPlainText(lines.join(QLatin1Char('\n')));
    const bool failed = s.failed > 0;
    QString failHead = s.failed == 1 ? say("1 file could not be exported.") : say("%1 files could not be exported.").arg(locale.toString(s.failed));
    if (quint64(s.failedPaths.size()) < s.failed) failHead += QLatin1Char(' ') + say("The first %1 are listed.").arg(locale.toString(s.failedPaths.size()));
    m_failHead->setText(failHead);
    m_failHead->setVisible(failed);
    m_failures->setVisible(failed && !s.failedPaths.isEmpty());

    // Running Export again into the same folder is how a stopped or partly failed export is finished.
    QString retry;
    if (s.cancelled) retry = say("Run Export again into the same folder to finish it.");
    else if (failed && s.incomplete) retry = say("Run Export again into the same folder to retry these and to add what is missing.");
    else if (failed) retry = say("Run Export again into the same folder to retry these.");
    else if (s.incomplete) retry = say("Run Export again into the same folder later to add what is missing.");
    m_retry->setText(retry);
    m_retry->setVisible(!retry.isEmpty());
    m_open->setVisible(s.stopReason.isEmpty() || s.written + s.alreadyThere > 0);
    m_steps->setCurrentIndex(int(Step::Finished));
}

} // namespace jd
