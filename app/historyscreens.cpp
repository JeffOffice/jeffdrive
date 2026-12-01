#include "historyscreens.h"

#include "pagekit.h"

#include "app/icons.h"
#include "app/plaintext.h"

#include <QAbstractTableModel>
#include <QCalendarWidget>
#include <QCoreApplication>
#include <QDateEdit>
#include <QDir>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontMetrics>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QStyledItemDelegate>
#include <QProgressBar>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollBar>
#include <QStackedWidget>
#include <QTableView>
#include <QVBoxLayout>

namespace jd {

namespace {

QString say(const char *text) { return QCoreApplication::translate("jd::HistoryScreens", text); }

QPushButton *makeButton(QWidget *parent, const char *name, const QString &text, bool primary = false)
{
    auto *b = new QPushButton(text, parent);
    b->setObjectName(QLatin1String(name));
    b->setAccessibleName(text);
    b->setAutoDefault(false);
    if (primary) b->setProperty("primary", true);
    return b;
}

// A label that keeps its whole text (what a reader or a test asks for) and draws it cut short in the middle when the room is small.
// A file's name is shown this way, never wrapped, never read as markup.
class ElidedLabel : public QLabel {
public:
    explicit ElidedLabel(QWidget *parent) : QLabel(parent)
    {
        setTextFormat(Qt::PlainText);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    }
    void setFullText(const QString &t)
    {
        setText(t);
        setToolTip(jp::plainToolTip(t));
        updateGeometry();
    }
    QSize minimumSizeHint() const override { return QSize(40, QLabel::sizeHint().height()); }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setPen(palette().color(QPalette::WindowText));
        const QRect r = contentsRect();
        p.drawText(r, int(alignment()) | Qt::AlignVCenter, fontMetrics().elidedText(text(), Qt::ElideMiddle, r.width()));
    }
};

// The role a row's data answers "is this cell quiet (gray)?" on: the delegate grays it unless the row is selected (gray on the
// selection's blue cannot be read).
constexpr int kQuietRole = Qt::UserRole + 1;

class QuietDelegate : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

protected:
    void initStyleOption(QStyleOptionViewItem *option, const QModelIndex &index) const override
    {
        QStyledItemDelegate::initStyleOption(option, index);
        if (index.data(kQuietRole).toBool() && !(option->state & QStyle::State_Selected)) option->palette.setColor(QPalette::Text, jp::uiMuted());
    }
};

void unlink(QLayout *l)
{
    while (QLayoutItem *item = l->takeAt(0)) {
        if (QWidget *w = item->widget()) {
            w->hide();
            w->setParent(nullptr);   // (gone from its parent at once; deleted when control returns to the event loop)
            w->deleteLater();
        }
        delete item;
    }
}

QString dashed(const QStringList &parts)
{
    QStringList kept;
    for (const QString &p : parts)
        if (!p.isEmpty()) kept << p;
    return kept.join(QStringLiteral(" · "));
}

} // namespace

// The lists are the views' own rows: the model keeps the page of rows it has read and the table asks only for the rows it draws,
// so a drive with 50,000 deleted files costs a page at a time (Show more, or the end of the scroll).
class RowsModel : public QAbstractTableModel {
public:
    using QAbstractTableModel::QAbstractTableModel;
    void setSource(HistoryModel *m) { m_source = m; }
    int rowCount(const QModelIndex &parent = QModelIndex()) const override { return parent.isValid() ? 0 : m_count; }
    // The list changed: new rows at the end are added (the selection stays), anything else starts the view over.
    void changed(int now)
    {
        if (m_count > 0 && now > m_count) {
            beginInsertRows(QModelIndex(), m_count, now - 1);
            m_count = now;
            endInsertRows();
        } else if (now != m_count) {
            beginResetModel();
            m_count = now;
            endResetModel();
        } else if (now > 0) {
            Q_EMIT dataChanged(index(0, 0), index(now - 1, columnCount() - 1));
        }
    }

protected:
    QPointer<HistoryModel> m_source;
    int m_count = 0;
};

namespace {

class VersionsTableModel : public RowsModel {
public:
    using RowsModel::RowsModel;
    int columnCount(const QModelIndex &parent = QModelIndex()) const override { return parent.isValid() ? 0 : 3; }
    const VersionRow *row(int i) const
    {
        if (!m_source || i < 0 || size_t(i) >= m_source->versions().size()) return nullptr;
        return &m_source->versions()[size_t(i)];
    }
    QString whenColumn(const VersionRow &v) const
    {
        QStringList parts{v.whenText};
        if (v.isDelete) parts << say("deleted");
        else if (v.current) parts << say("current");
        parts << v.availText;
        return dashed(parts);
    }
    QVariant data(const QModelIndex &ix, int role) const override
    {
        const VersionRow *v = row(ix.row());
        if (!v) return {};
        switch (role) {
        case Qt::DisplayRole:
            return ix.column() == 0 ? whenColumn(*v) : ix.column() == 1 ? v->computer : (v->isDelete ? QString() : v->sizeText);
        case Qt::ToolTipRole:
            return jp::plainToolTip(dashed({whenColumn(*v), v->computer, v->isDelete ? QString() : v->sizeText}));
        case Qt::AccessibleTextRole:
            return dashed({whenColumn(*v), v->computer, v->isDelete ? QString() : v->sizeText});
        case Qt::TextAlignmentRole:
            return int((ix.column() == 2 ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignVCenter);
        case kQuietRole: return v->avail == Avail::NotAvailable || ix.column() > 0;
        default: return {};
        }
    }
    QVariant headerData(int section, Qt::Orientation o, int role) const override
    {
        if (o == Qt::Horizontal && role == Qt::TextAlignmentRole) return int((section == 2 ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignVCenter);
        if (o != Qt::Horizontal || role != Qt::DisplayRole) return {};
        return section == 0 ? say("When") : section == 1 ? say("Computer") : say("Size");
    }
};

class DeletedTableModel : public RowsModel {
public:
    using RowsModel::RowsModel;
    int columnCount(const QModelIndex &parent = QModelIndex()) const override { return parent.isValid() ? 0 : 5; }
    const DeletedRow *row(int i) const
    {
        if (!m_source || i < 0 || size_t(i) >= m_source->deleted().size()) return nullptr;
        return &m_source->deleted()[size_t(i)];
    }
    static QString deletedColumn(const DeletedRow &d) { return dashed({d.whenText, d.availText}); }
    QVariant data(const QModelIndex &ix, int role) const override
    {
        const DeletedRow *d = row(ix.row());
        if (!d) return {};
        const QString where = d->folder.isEmpty() ? QString() : d->folder;
        switch (role) {
        case Qt::DisplayRole:
            switch (ix.column()) {
            case 0: return d->name;
            case 1: return where;
            case 2: return deletedColumn(*d);
            case 3: return d->computer;
            default: return d->sizeText;
            }
        case Qt::ToolTipRole: return jp::plainToolTip(d->path);
        case Qt::AccessibleTextRole: return dashed({d->name, where, deletedColumn(*d), d->computer, d->sizeText});
        case Qt::TextAlignmentRole: return int((ix.column() == 4 ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignVCenter);
        case kQuietRole: return d->avail == Avail::NotAvailable || ix.column() > 0;
        default: return {};
        }
    }
    QVariant headerData(int section, Qt::Orientation o, int role) const override
    {
        if (o == Qt::Horizontal && role == Qt::TextAlignmentRole) return int((section == 4 ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignVCenter);
        if (o != Qt::Horizontal || role != Qt::DisplayRole) return {};
        static const char *names[] = {QT_TRANSLATE_NOOP("jd::HistoryScreens", "Name"), QT_TRANSLATE_NOOP("jd::HistoryScreens", "Folder"),
                                      QT_TRANSLATE_NOOP("jd::HistoryScreens", "Deleted"), QT_TRANSLATE_NOOP("jd::HistoryScreens", "Computer"),
                                      QT_TRANSLATE_NOOP("jd::HistoryScreens", "Size")};
        return say(names[section]);
    }
};

// A table drawn as the pages' lists are: on a card, with no grid, rows of one height, and a quiet header.
QTableView *makeTable(QWidget *parent, const char *name, const QString &accessible, RowsModel *rows)
{
    auto *t = new QTableView(parent);
    t->setObjectName(QLatin1String(name));
    t->setAccessibleName(accessible);
    t->setModel(rows);
    t->setSelectionBehavior(QAbstractItemView::SelectRows);
    t->setSelectionMode(QAbstractItemView::SingleSelection);
    t->setEditTriggers(QAbstractItemView::NoEditTriggers);
    t->setShowGrid(false);
    t->setWordWrap(false);
    t->setTextElideMode(Qt::ElideMiddle);   // (a file name keeps its ending)
    t->setItemDelegate(new QuietDelegate(t));
    t->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    t->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    t->verticalHeader()->hide();
    t->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    t->verticalHeader()->setDefaultSectionSize(36);
    t->horizontalHeader()->setHighlightSections(false);
    t->horizontalHeader()->setSectionsClickable(false);
    t->horizontalHeader()->setStretchLastSection(false);
    t->setMinimumHeight(200);
    t->setFocusPolicy(Qt::StrongFocus);
    return t;
}

void styleTable(QTableView *t)
{
    t->setStyleSheet(QStringLiteral("QTableView { background: %1; border: 1px solid %2; border-radius: 8px; outline: 0; }"
                                    "QTableView::item { padding: 0 10px; border: none; }"
                                    "QHeaderView { background: transparent; border: none; }"
                                    "QHeaderView::section { background: transparent; color: %3; border: none; border-bottom: 1px solid %2; padding: 6px 10px; font-size: 11px; }")
                         .arg(jp::uiCard().name(), jp::uiLine().name(), jp::uiMuted().name()));
}

} // namespace

// ---- the restore in progress, and how it ended

RestoreStatus::RestoreStatus(QWidget *parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("restoreStatus"));
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    auto *card = new Card(this);
    outer->addWidget(card);
    auto *v = new QVBoxLayout(card);
    v->setContentsMargins(14, 12, 14, 12);
    v->setSpacing(6);
    m_card = card;
    m_headline = plainLabel(QString(), card, "restoreHeadline");
    QFont f = m_headline->font();
    f.setWeight(QFont::DemiBold);
    m_headline->setFont(f);
    m_bar = new QProgressBar(card);
    m_bar->setObjectName(QStringLiteral("restoreProgress"));
    m_bar->setTextVisible(false);
    m_bar->setFixedHeight(8);
    auto *current = new ElidedLabel(card);
    current->setObjectName(QStringLiteral("restoreCurrent"));
    m_current = current;
    m_details = new QVBoxLayout;
    m_details->setSpacing(4);
    v->addWidget(m_headline);
    v->addWidget(m_bar);
    v->addWidget(m_current);
    v->addLayout(m_details);
    auto *row = new QHBoxLayout;
    row->addStretch(1);
    m_cancel = makeButton(card, "cancelRestore", say("Cancel"));
    m_done = makeButton(card, "dismissRestore", say("Done"), true);
    row->addWidget(m_cancel);
    row->addWidget(m_done);
    v->addLayout(row);
    connect(m_cancel, &QPushButton::clicked, this, [this] {
        if (m_model) m_model->cancelRestore();
        m_cancel->setEnabled(false);   // (it stops at the next file)
    });
    connect(m_done, &QPushButton::clicked, this, [this] {
        clear();
        Q_EMIT dismissed();
    });
    clear();
}

void RestoreStatus::setModel(HistoryModel *model)
{
    if (m_model) disconnect(m_model, nullptr, this, nullptr);
    m_model = model;
    clear();
    if (!model) return;
    connect(model, &HistoryModel::restoreProgress, this, [this](const RestoreProgress &p) { onProgress(p); });
    connect(model, &HistoryModel::restoreFinished, this, [this](const RestoreReport &r) { onFinished(r); });
    if (model->restoring()) begin();   // (this page was made while a restore was running)
}

void RestoreStatus::clear()
{
    m_running = m_finished = false;
    unlink(m_details);
    setVisible(false);
}

void RestoreStatus::begin()
{
    unlink(m_details);
    m_running = true;
    m_finished = false;
    m_headline->setText(say("Restoring…"));
    m_bar->setRange(0, 0);   // (unknown until the first file ends)
    m_bar->show();
    static_cast<ElidedLabel *>(m_current)->setFullText(QString());
    m_current->hide();
    m_cancel->setEnabled(true);
    m_cancel->show();
    m_done->hide();
    m_card->setDanger(false);
    show();
}

void RestoreStatus::onProgress(const RestoreProgress &p)
{
    if (!m_running) return;
    // The count is the files finished; the line below names the one being worked on now.
    QString count = p.text.isEmpty() ? say("Restoring…") : p.text;
    if (p.filesTotal > 0) {
        const QString done = QLocale().toString(p.filesDone), total = QLocale().toString(p.filesTotal);
        count = p.filesTotal == 1 ? say("%1 of %2 file restored").arg(done, total) : say("%1 of %2 files restored").arg(done, total);
    }
    m_headline->setText(count);
    if (p.filesTotal > 0) {
        m_bar->setRange(0, int(qMin<quint64>(p.filesTotal, 1000000)));
        m_bar->setValue(int(qMin<quint64>(p.filesDone, 1000000)));
    }
    static_cast<ElidedLabel *>(m_current)->setFullText(p.current.isEmpty() ? QString() : say("Restoring: %1").arg(p.current));
    m_current->setVisible(!p.current.isEmpty());
}

void RestoreStatus::onFinished(const RestoreReport &r)
{
    if (!m_running) return;
    m_running = false;
    m_finished = true;
    m_headline->setText(r.headline);
    m_bar->hide();
    m_current->hide();
    unlink(m_details);
    for (const QString &d : r.details) m_details->addWidget(plainLabel(d, this, "restoreDetail"));
    m_cancel->hide();
    m_done->show();
    const bool bad = r.state == RestoreReport::State::Refused || r.state == RestoreReport::State::NotConnected || r.state == RestoreReport::State::NotRunning ||
                     r.state == RestoreReport::State::Failed;
    m_card->setDanger(bad);
    Q_EMIT restoreEnded(r);
}

// ---- what the three pages share

HistoryPage::HistoryPage(const QString &title, QWidget *parent) : QWidget(parent)
{
    onWindowColor(this);
    auto *v = new QVBoxLayout(this);
    v->setContentsMargins(32, 28, 32, 28);
    v->setSpacing(10);
    v->addWidget(titleLabel(title, this, 20));
    m_problem = plainLabel(QString(), this, "problemLabel");
    setColor(m_problem, jp::uiDanger());
    m_problem->hide();
    v->addWidget(m_problem);

    auto *bar = new Card(this);
    bar->setObjectName(QStringLiteral("outOfDateBar"));
    m_outOfDateBar = bar;
    auto *bh = new QHBoxLayout(bar);
    bh->setContentsMargins(14, 10, 14, 10);
    bh->setSpacing(10);
    m_outOfDate = plainLabel(QString(), bar, "outOfDateText");
    m_refresh = makeButton(bar, "refresh", say("Refresh"));
    bh->addWidget(m_outOfDate, 1);
    bh->addWidget(m_refresh);
    bar->hide();
    v->addWidget(bar);
    connect(m_refresh, &QPushButton::clicked, this, [this] {
        reload();
        syncOutOfDate();
    });

    m_content = new QVBoxLayout;
    m_content->setSpacing(10);
    v->addLayout(m_content, 1);
    m_status = new RestoreStatus(this);   // (the page puts it where it goes)
    connect(m_status, &RestoreStatus::restoreEnded, this, [this] { updateEnabled(); });
}

void HistoryPage::setModel(HistoryModel *model)
{
    if (m_model) disconnect(m_model, nullptr, this, nullptr);
    m_model = model;
    m_status->setModel(model);
    if (model) {
        connect(model, &HistoryModel::problemChanged, this, [this] { syncProblem(); });
        connect(model, &HistoryModel::listFailed, this, [this](const QString &s) { showProblem(s); });
        connect(model, &HistoryModel::previewFailed, this, [this](const QString &s) { showProblem(s); });
        connect(model, &HistoryModel::busyChanged, this, [this] { updateEnabled(); });
        connect(model, &HistoryModel::outOfDateChanged, this, [this] { syncOutOfDate(); });
    }
    attached();
    syncProblem();
    syncOutOfDate();
    updateEnabled();
}

void HistoryPage::syncProblem()
{
    // (no model at all: no drive is set up here)
    showProblem(m_model ? m_model->problem().sentence : HistoryModel::fateSentence(Fate::NotConnected));
}

void HistoryPage::showProblem(const QString &sentence)
{
    m_shown = sentence;
    m_problem->setText(sentence);
    m_problem->setVisible(!sentence.isEmpty());
}

QString HistoryPage::problemText() const { return m_shown; }

void HistoryPage::syncOutOfDate()
{
    const bool on = m_model && m_model->outOfDate();
    if (on) m_outOfDate->setText(m_model->outOfDateText());
    m_outOfDateBar->setVisible(on);
}

bool HistoryPage::outOfDateShown() const { return !m_outOfDateBar->isHidden(); }

void HistoryPage::started(const Started &s)
{
    if (!s.ok) {
        showProblem(s.reason);
        return;
    }
    showProblem(QString());
    m_status->begin();
    updateEnabled();
}

void HistoryPage::changeEvent(QEvent *e)
{
    QWidget::changeEvent(e);
    if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::PaletteChange) {
        if (m_applying || !m_problem) return;   // (or still being built)
        m_applying = true;
        onWindowColor(this);
        setColor(m_problem, jp::uiDanger());
        for (QLabel *l : m_muted) setColor(l, jp::uiMuted());
        for (QTableView *t : findChildren<QTableView *>()) styleTable(t);
        m_applying = false;
    }
}

void HistoryPage::addMuted(QLabel *l)
{
    setColor(l, jp::uiMuted());
    m_muted << l;
}

// ---- Version History

VersionHistoryPage::VersionHistoryPage(QWidget *parent) : HistoryPage(say("Version History"), parent)
{
    auto *top = new QHBoxLayout;
    top->setSpacing(10);
    auto *name = new ElidedLabel(this);
    name->setObjectName(QStringLiteral("fileName"));
    m_name = name;
    m_choose = makeButton(this, "chooseFile", say("Choose File…"));
    top->addWidget(m_name, 1);
    top->addWidget(m_choose);
    content()->addLayout(top);

    m_hint = plainLabel(QString(), this, "versionsHint");
    addMuted(m_hint);
    content()->addWidget(m_hint);
    m_rows = new VersionsTableModel(this);
    m_table = makeTable(this, "versionList", say("Versions of this file"), m_rows);
    styleTable(m_table);
    auto *h = m_table->horizontalHeader();
    h->setSectionResizeMode(0, QHeaderView::Stretch);
    h->setSectionResizeMode(1, QHeaderView::Fixed);
    h->setSectionResizeMode(2, QHeaderView::Fixed);
    m_table->setColumnWidth(1, 150);
    m_table->setColumnWidth(2, 90);
    content()->addWidget(m_table, 1);

    m_more = makeButton(this, "showMore", say("Show more"));
    m_more->setAccessibleName(say("Show more versions"));
    auto *moreRow = new QHBoxLayout;
    moreRow->addWidget(m_more);
    moreRow->addStretch(1);
    content()->addLayout(moreRow);
    auto *note = plainLabel(say("Restoring keeps the version you have now in this list, so you can go back."), this, "versionsNote");
    addMuted(note);
    content()->addWidget(note);

    auto *buttons = new QHBoxLayout;
    buttons->setSpacing(8);
    m_save = makeButton(this, "saveCopy", say("Save a Copy As…"));
    m_restore = makeButton(this, "restoreVersion", say("Restore This Version"), true);
    buttons->addStretch(1);
    buttons->addWidget(m_save);
    buttons->addWidget(m_restore);
    content()->addLayout(buttons);
    content()->addWidget(restoreStatus());

    connect(m_choose, &QPushButton::clicked, this, [this] { pickFile(); });
    connect(m_more, &QPushButton::clicked, this, [this] {
        if (model()) model()->moreVersions();
        updateEnabled();
    });
    connect(m_restore, &QPushButton::clicked, this, [this] {
        const int r = selectedRow();
        if (model() && r >= 0) started(model()->restoreVersion(r));
    });
    connect(m_save, &QPushButton::clicked, this, [this] { saveCopy(); });
    connect(m_table->selectionModel(), &QItemSelectionModel::selectionChanged, this, [this] { updateEnabled(); });
    updateEnabled();
}

void VersionHistoryPage::attached()
{
    m_rows->setSource(model());
    if (model()) {
        connect(model(), &HistoryModel::versionsChanged, this, [this] {
            m_rows->changed(int(model()->versions().size()));
            updateEnabled();
        });
    }
    m_rows->changed(model() ? int(model()->versions().size()) : 0);
    // (a page made after a list was opened shows that list)
    if (model() && m_file.isEmpty() && !model()->versionsPath().isEmpty()) {
        m_file = model()->versionsPath();
        static_cast<ElidedLabel *>(m_name)->setFullText(m_file);
    }
}

void VersionHistoryPage::showFile(const QString &relativePath)
{
    m_file = relativePath;
    static_cast<ElidedLabel *>(m_name)->setFullText(relativePath);
    showProblem(QString());
    if (model()) model()->openVersions(relativePath);
    updateEnabled();
}

void VersionHistoryPage::showLocalFile(const QString &path)
{
    if (m_folder.isEmpty()) {
        showProblem(say("JeffDrive does not know where the drive's folder is."));
        return;
    }
    const QDir drive(m_folder);
    const QString rel = drive.relativeFilePath(QFileInfo(path).absoluteFilePath());
    if (rel.isEmpty() || rel == QLatin1String(".") || rel.startsWith(QLatin1String("../")) || rel == QLatin1String("..") || QDir::isAbsolutePath(rel)) {
        showProblem(say("Choose a file inside the JeffDrive folder."));
        return;
    }
    showFile(rel);
}

void VersionHistoryPage::pickFile()
{
    const QString path = chooseFile ? chooseFile() : QFileDialog::getOpenFileName(this, say("Choose a File"), m_folder);
    if (!path.isEmpty()) showLocalFile(path);
}

void VersionHistoryPage::reload()
{
    if (!m_file.isEmpty() && model()) model()->openVersions(m_file);
}

int VersionHistoryPage::selectedRow() const
{
    const QModelIndexList rows = m_table->selectionModel()->selectedRows();
    return rows.isEmpty() ? -1 : rows.first().row();
}

void VersionHistoryPage::saveCopy()
{
    const int r = selectedRow();
    if (!model() || r < 0 || size_t(r) >= model()->versions().size()) return;
    const QFileInfo info(m_file);
    const QString day = QLocale().toString(model()->versions()[size_t(r)].when.date(), QStringLiteral("MMMM d"));
    const QString above = info.path() == QLatin1String(".") ? QString() : info.path() + QLatin1Char('/');
    const QString suggested = QDir(m_folder).filePath(above + info.completeBaseName() + QStringLiteral(" (") + day + QLatin1Char(')') +
                                                      (info.suffix().isEmpty() ? QString() : QLatin1Char('.') + info.suffix()));
    const QString chosen = chooseCopyName ? chooseCopyName(suggested) : QFileDialog::getSaveFileName(this, say("Save a Copy As"), suggested);
    if (chosen.isEmpty()) return;
    const QString rel = QDir(m_folder).relativeFilePath(QFileInfo(chosen).absoluteFilePath());
    if (m_folder.isEmpty() || rel.startsWith(QLatin1String("../")) || rel == QLatin1String("..") || QDir::isAbsolutePath(rel)) {
        showProblem(say("Choose a place inside the JeffDrive folder."));
        return;
    }
    started(model()->saveVersionAs(r, rel));
}

void VersionHistoryPage::updateEnabled()
{
    HistoryModel *m = model();
    const bool idle = m && !busy();
    const int r = selectedRow();
    const VersionRow *v = (m && r >= 0 && size_t(r) < m->versions().size()) ? &m->versions()[size_t(r)] : nullptr;
    m_choose->setEnabled(idle);
    const bool more = m && !m_file.isEmpty() && m->versionsHaveMore();
    m_more->setVisible(more);
    m_more->setEnabled(idle && !m->versionsLoading());
    m_restore->setEnabled(idle && v && !v->isDelete && !v->current && v->avail != Avail::NotAvailable);
    m_save->setEnabled(idle && v && !v->isDelete && v->avail != Avail::NotAvailable);
    // what the list says when it has no rows
    const int rows = m ? int(m->versions().size()) : 0;
    QString hint;
    if (m_file.isEmpty()) hint = say("Choose a file in your JeffDrive folder to see its earlier versions.");
    else if (m && m->versionsLoading() && rows == 0) hint = say("Looking for earlier versions…");
    else if (rows == 0 && m && problemText().isEmpty()) hint = say("This file has no earlier versions.");
    m_hint->setText(hint);
    m_hint->setVisible(!hint.isEmpty());
    m_table->setVisible(hint.isEmpty() || rows > 0);
}

// ---- Deleted Files

DeletedFilesPage::DeletedFilesPage(QWidget *parent) : HistoryPage(say("Deleted Files"), parent)
{
    auto *top = new QHBoxLayout;
    top->setSpacing(10);
    m_folder = new QLineEdit(this);
    m_folder->setObjectName(QStringLiteral("folderBox"));
    m_folder->setPlaceholderText(say("The whole drive, or type a folder name"));
    m_folder->setAccessibleName(say("Folder"));
    auto *show = makeButton(this, "showFolder", say("Show"));
    top->addWidget(m_folder, 1);
    top->addWidget(show);
    content()->addLayout(top);

    m_hint = plainLabel(QString(), this, "deletedHint");
    addMuted(m_hint);
    content()->addWidget(m_hint);
    m_rows = new DeletedTableModel(this);
    m_table = makeTable(this, "deletedList", say("Deleted files"), m_rows);
    styleTable(m_table);
    auto *h = m_table->horizontalHeader();
    h->setSectionResizeMode(0, QHeaderView::Stretch);
    for (int c = 1; c < 5; ++c) h->setSectionResizeMode(c, QHeaderView::Fixed);
    m_table->setColumnWidth(1, 110);
    m_table->setColumnWidth(2, 150);
    m_table->setColumnWidth(3, 90);
    m_table->setColumnWidth(4, 80);
    content()->addWidget(m_table, 1);

    m_more = makeButton(this, "showMore", say("Show more"));
    m_more->setAccessibleName(say("Show more deleted files"));
    auto *moreRow = new QHBoxLayout;
    moreRow->addWidget(m_more);
    moreRow->addStretch(1);
    content()->addLayout(moreRow);

    auto *buttons = new QHBoxLayout;
    buttons->setSpacing(8);
    m_restoreFolder = makeButton(this, "restoreFolder", say("Restore All Deleted Files"));
    m_restore = makeButton(this, "restoreDeleted", say("Restore"), true);
    buttons->addStretch(1);
    buttons->addWidget(m_restoreFolder);
    buttons->addWidget(m_restore);
    content()->addLayout(buttons);
    content()->addWidget(restoreStatus());

    connect(m_folder, &QLineEdit::returnPressed, this, [this] { showFolder(m_folder->text().trimmed()); });
    connect(show, &QPushButton::clicked, this, [this] { showFolder(m_folder->text().trimmed()); });
    connect(m_folder, &QLineEdit::textChanged, this, [this] { updateEnabled(); });
    connect(m_more, &QPushButton::clicked, this, [this] {
        if (model()) model()->moreDeleted();
        updateEnabled();
    });
    connect(m_restore, &QPushButton::clicked, this, [this] {
        const int r = selectedRow();
        if (model() && r >= 0) started(model()->restoreDeleted(r));
    });
    connect(m_restoreFolder, &QPushButton::clicked, this, [this] { askRestoreAll(); });
    connect(m_table->selectionModel(), &QItemSelectionModel::selectionChanged, this, [this] { updateEnabled(); });
    connect(m_table->verticalScrollBar(), &QScrollBar::valueChanged, this, [this] { loadMoreIfAtEnd(); });
    updateEnabled();
}

// Restoring everything in a folder (or the drive) is asked first, and says only what is known: the count when the list was read for
// this folder, and the size when every row is here.
void DeletedFilesPage::askRestoreAll()
{
    HistoryModel *m = model();
    if (!m || m_confirm) return;
    const QString folder = m_folder->text().trimmed();
    const bool known = folder == m_listed && !m->deletedLoading() && m->deletedTotal() > 0;
    const QString where = folder.isEmpty() ? say("your whole drive") : say("the folder \u201c%1\u201d").arg(folder);
    QString text;
    if (!known) {
        text = say("All deleted files in %1 will be restored.").arg(where);
    } else {
        const QLocale loc;
        const QString files = HistoryModel::filesText(quint64(m->deletedTotal()), loc);
        if (m->deletedHaveMore()) {
            text = say("%1 from %2 will be restored.").arg(files, where);
        } else {
            qint64 bytes = 0;
            for (const DeletedRow &d : m->deleted()) bytes += d.size;
            text = say("%1 (%2) from %3 will be restored.").arg(files, loc.formattedDataSize(bytes, 1, QLocale::DataSizeTraditionalFormat), where);
        }
    }
    m_confirm = new QMessageBox(QMessageBox::Question, say("Restore All Deleted Files?"), text, QMessageBox::Yes | QMessageBox::Cancel, this);
    m_confirm->setObjectName(QStringLiteral("confirmRestoreAll"));
    m_confirm->setTextFormat(Qt::PlainText);
    m_confirm->setInformativeText(say("They return to the folders they were deleted from."));
    m_confirm->button(QMessageBox::Yes)->setText(say("Restore"));
    m_confirm->button(QMessageBox::Cancel)->setText(say("Cancel"));
    m_confirm->setDefaultButton(QMessageBox::Cancel);
    m_confirm->setEscapeButton(QMessageBox::Cancel);
    m_confirm->setWindowModality(Qt::WindowModal);
    m_confirm->setAttribute(Qt::WA_DeleteOnClose);
    connect(m_confirm, &QMessageBox::finished, this, [this, folder](int result) {
        m_confirm = nullptr;
        if (result == QMessageBox::Yes && model()) started(model()->restoreDeletedFolder(folder));
    });
    m_confirm->open();
}

void DeletedFilesPage::attached()
{
    m_rows->setSource(model());
    if (!model()) {
        m_rows->changed(0);
        return;
    }
    connect(model(), &HistoryModel::deletedChanged, this, [this] {
        m_rows->changed(int(model()->deleted().size()));
        updateEnabled();
        loadMoreIfAtEnd();
    });
    m_rows->changed(0);
    m_listed = m_folder->text().trimmed();
    model()->openDeleted(m_listed);
}

void DeletedFilesPage::showFolder(const QString &folder)
{
    m_folder->setText(folder);
    showProblem(QString());
    m_listed = folder.trimmed();
    if (model()) model()->openDeleted(folder);
    updateEnabled();
}

void DeletedFilesPage::reload()
{
    m_listed = m_folder->text().trimmed();
    if (model()) model()->openDeleted(m_listed);
}

int DeletedFilesPage::selectedRow() const
{
    const QModelIndexList rows = m_table->selectionModel()->selectedRows();
    return rows.isEmpty() ? -1 : rows.first().row();
}

// The list is read a page at a time: the next page comes when the scroll reaches the end.
void DeletedFilesPage::loadMoreIfAtEnd()
{
    HistoryModel *m = model();
    if (!m || busy() || m->deletedLoading() || !m->deletedHaveMore()) return;
    QScrollBar *bar = m_table->verticalScrollBar();
    if (bar->maximum() > 0 && bar->value() >= bar->maximum()) m->moreDeleted();
}

void DeletedFilesPage::updateEnabled()
{
    HistoryModel *m = model();
    const bool idle = m && !busy();
    const int r = selectedRow();
    const DeletedRow *d = (m && r >= 0 && size_t(r) < m->deleted().size()) ? &m->deleted()[size_t(r)] : nullptr;
    m_folder->setEnabled(idle);
    for (QPushButton *b : findChildren<QPushButton *>(QStringLiteral("showFolder"))) b->setEnabled(idle);
    m_more->setVisible(m && m->deletedHaveMore());
    m_more->setEnabled(idle && !m->deletedLoading());
    m_restore->setEnabled(idle && d && d->avail != Avail::NotAvailable);
    const bool any = m && (m->deletedTotal() > 0 || !m->deleted().empty());
    const bool whole = m_folder->text().trimmed().isEmpty();
    m_restoreFolder->setText(whole ? say("Restore All Deleted Files") : say("Restore All in This Folder"));
    m_restoreFolder->setAccessibleName(m_restoreFolder->text());
    m_restoreFolder->setEnabled(idle && any);
    const int rows = m ? int(m->deleted().size()) : 0;
    QString hint;
    if (m && m->deletedLoading() && rows == 0) hint = say("Looking for deleted files…");
    else if (rows == 0 && m && problemText().isEmpty()) hint = whole ? say("No files have been deleted from this drive.") : say("No deleted files were found in that folder.");
    m_hint->setText(hint);
    m_hint->setVisible(!hint.isEmpty());
    m_table->setVisible(hint.isEmpty() || rows > 0);
}

// ---- Restore to a Day

RestoreDayPage::RestoreDayPage(QWidget *parent) : HistoryPage(say("Restore to a Day"), parent)
{
    m_steps = new QStackedWidget(this);
    content()->addWidget(m_steps);
    content()->addWidget(restoreStatus());
    content()->addStretch(1);

    // 1: choose the day
    auto *pick = new QWidget(m_steps);
    auto *pv = new QVBoxLayout(pick);
    pv->setContentsMargins(0, 0, 0, 0);
    pv->setSpacing(10);
    auto *intro = plainLabel(say("Choose a day. JeffDrive shows you what would change before it changes anything."), pick, "dayIntro");
    addMuted(intro);
    pv->addWidget(intro);
    auto *form = new QGridLayout;
    form->setHorizontalSpacing(12);
    form->setVerticalSpacing(8);
    auto *whatLabel = plainLabel(say("Restore"), pick, "whatLabel");
    auto *whatValue = plainLabel(say("Your whole drive"), pick, "whatValue");
    auto *label = plainLabel(say("To how it was"), pick, "dayLabel");
    label->setWordWrap(false);
    addMuted(whatLabel);
    addMuted(label);
    m_day = new QDateEdit(pick);
    m_day->setObjectName(QStringLiteral("dayPicker"));
    m_day->setCalendarPopup(true);
    m_day->setDisplayFormat(QStringLiteral("MMMM d, yyyy"));
    m_day->setAccessibleName(say("Day"));
    m_day->setMinimumDate(QDate(2000, 1, 1));
    label->setBuddy(m_day);
    auto *dayRow = new QHBoxLayout;
    auto *endOfDay = plainLabel(say("at the end of that day"), pick, "endOfDay");
    endOfDay->setWordWrap(false);
    addMuted(endOfDay);
    dayRow->setSpacing(10);
    m_day->setMinimumWidth(m_day->fontMetrics().horizontalAdvance(QStringLiteral("September 30, 2026")) + 56);
    dayRow->addWidget(m_day);
    dayRow->addWidget(endOfDay);
    dayRow->addStretch(1);
    form->addWidget(whatLabel, 0, 0);
    form->addWidget(whatValue, 0, 1);
    form->addWidget(label, 1, 0);
    form->addLayout(dayRow, 1, 1);
    form->setColumnStretch(1, 1);
    pv->addLayout(form);
    auto *pickButtons = new QHBoxLayout;
    m_preview = makeButton(pick, "previewDay", say("See What Will Change"), true);
    pickButtons->addWidget(m_preview);
    pickButtons->addStretch(1);
    pv->addLayout(pickButtons);
    pv->addStretch(1);
    m_steps->addWidget(pick);

    // 2: a preview is being made
    auto *wait = new QWidget(m_steps);
    auto *wv = new QVBoxLayout(wait);
    wv->setContentsMargins(0, 0, 0, 0);
    wv->setSpacing(10);
    wv->addWidget(plainLabel(say("Looking at your files…"), wait, "waitLabel"));
    auto *bar = new QProgressBar(wait);
    bar->setRange(0, 0);
    bar->setTextVisible(false);
    bar->setFixedHeight(8);
    wv->addWidget(bar);
    m_cancelPreview = makeButton(wait, "cancelPreview", say("Cancel"));
    auto *wb = new QHBoxLayout;
    wb->addWidget(m_cancelPreview);
    wb->addStretch(1);
    wv->addLayout(wb);
    wv->addStretch(1);
    m_steps->addWidget(wait);

    // 3: what will change
    auto *confirm = new QWidget(m_steps);
    auto *cv = new QVBoxLayout(confirm);
    cv->setContentsMargins(0, 0, 0, 0);
    cv->setSpacing(8);
    auto *heading = sectionHeading(say("What will change"), confirm, "changeHeading");
    addMuted(heading);
    cv->addWidget(heading);
    auto *card = new Card(confirm);
    card->setObjectName(QStringLiteral("explanation"));
    m_lines = new QVBoxLayout(card);
    m_lines->setContentsMargins(14, 12, 14, 12);
    m_lines->setSpacing(8);
    cv->addWidget(card);
    cv->addSpacing(4);
    m_confirmButtons = new QHBoxLayout;
    m_confirmButtons->setSpacing(8);
    cv->addLayout(m_confirmButtons);
    cv->addStretch(1);
    m_steps->addWidget(confirm);

    connect(m_preview, &QPushButton::clicked, this, [this] { startPreview(); });
    connect(m_cancelPreview, &QPushButton::clicked, this, [this] {
        if (model()) model()->cancelPreview();
        backToPick();
    });
    connect(restoreStatus(), &RestoreStatus::dismissed, this, [this] { backToPick(); });
    setToday(QDate());
}

void RestoreDayPage::setToday(const QDate &today)
{
    m_today = today.isValid() ? today : QDate::currentDate();
    m_day->setMaximumDate(m_today);
    m_day->setDate(m_today.addDays(-1) < m_day->minimumDate() ? m_today : m_today.addDays(-1));
}

void RestoreDayPage::attached()
{
    if (!model()) return;
    connect(model(), &HistoryModel::previewReady, this, [this](const DayPreview &p) { showPreview(p); });
    connect(model(), &HistoryModel::previewFailed, this, [this] { m_steps->setCurrentIndex(0); });
    connect(model(), &HistoryModel::previewCancelled, this, [this] { m_steps->setCurrentIndex(0); });
}

RestoreDayPage::Step RestoreDayPage::step() const
{
    if (restoreStatus()->running()) return Step::Restoring;
    if (restoreStatus()->finished()) return Step::Finished;
    switch (m_steps->currentIndex()) {
    case 1: return Step::Waiting;
    case 2: return Step::Confirm;
    default: return Step::Pick;
    }
}

void RestoreDayPage::showPreview(const DayPreview &preview)
{
    m_plan = preview;
    unlink(m_lines);
    for (const PreviewLine &l : preview.explanation) {
        QLabel *label = plainLabel(l.text, m_lines->parentWidget(), "explanationLine");
        if (l.emphasized) {   // (the one sentence about files moving: bold comes from the font, never from the text)
            QFont f = label->font();
            f.setBold(true);
            label->setFont(f);
        }
        m_lines->addWidget(label);
    }
    unlink(m_confirmButtons);
    QWidget *host = m_steps->widget(2);
    m_close = m_restore = m_cancel = nullptr;
    if (preview.canApply) {
        m_cancel = makeButton(host, "cancelButton", say("Cancel"));
        m_restore = makeButton(host, "restoreDay", say("Restore"), true);
        m_confirmButtons->addStretch(1);
        m_confirmButtons->addWidget(m_cancel);
        m_confirmButtons->addWidget(m_restore);
        connect(m_cancel, &QPushButton::clicked, this, [this] { backToPick(); });
        connect(m_restore, &QPushButton::clicked, this, [this] { restore(); });
    } else {   // (nothing would change: there is nothing to press but Close)
        m_close = makeButton(host, "closeButton", say("Close"));
        m_confirmButtons->addStretch(1);
        m_confirmButtons->addWidget(m_close);
        connect(m_close, &QPushButton::clicked, this, [this] { backToPick(); });
    }
    m_steps->setCurrentIndex(2);
    for (QPushButton *b : {m_cancel, m_restore, m_close})
        if (b) b->show();
    updateEnabled();
}

void RestoreDayPage::startPreview()
{
    if (!model()) return;
    const QDate day = m_day->date();
    const QDateTime moment = day >= m_today ? QDateTime::currentDateTime() : QDateTime(day, QTime(23, 59, 59, 999));
    const Started s = model()->previewDay(moment);
    if (!s.ok) {
        showProblem(s.reason);
        return;
    }
    showProblem(QString());
    m_steps->setCurrentIndex(1);
    updateEnabled();
}

void RestoreDayPage::restore()
{
    if (!model()) return;
    const Started s = model()->applyDay(m_plan);
    started(s);
    if (s.ok) {
        m_steps->hide();
        updateEnabled();
    }
}

void RestoreDayPage::backToPick()
{
    if (model()) model()->dropPreview();
    restoreStatus()->clear();
    unlink(m_lines);
    unlink(m_confirmButtons);
    m_close = m_restore = m_cancel = nullptr;
    m_steps->setCurrentIndex(0);
    m_steps->show();
    updateEnabled();
}

void RestoreDayPage::reload()
{
    backToPick();
}

void RestoreDayPage::updateEnabled()
{
    const bool idle = model() && !busy();
    m_preview->setEnabled(idle);
    m_day->setEnabled(idle);
    if (m_restore) m_restore->setEnabled(idle);
    if (!restoreStatus()->running() && !restoreStatus()->finished()) m_steps->show();
}

} // namespace jd
