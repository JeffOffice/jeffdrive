#include "statuspage.h"

#include "statusmodel.h"
#include "trayicons.h"

#include "app/icons.h"

#include <QAction>
#include <QEvent>
#include <QFrame>
#include <QGridLayout>
#include <QPainter>
#include <QProgressBar>
#include <QTimer>
#include <QCoreApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QVBoxLayout>

namespace jd {

namespace {
// the page sits on the window color, not the scroll area's gray
void onWindowColor(QWidget *w)
{
    QPalette pal = w->palette();
    pal.setColor(QPalette::Window, jp::uiWindow());
    w->setPalette(pal);
    w->setAutoFillBackground(true);
}
// A frame with the card's color and line; red when it holds a problem.
class Card : public QFrame {
public:
    explicit Card(QWidget *parent) : QFrame(parent) { setFrameShape(QFrame::NoFrame); }
    void setDanger(bool on)
    {
        m_danger = on;
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setBrush(jp::uiCard());
        p.setPen(m_danger ? jp::uiDanger() : jp::uiLine());
        p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 8, 8);
    }
    void changeEvent(QEvent *e) override
    {
        QFrame::changeEvent(e);
        if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::StyleChange) update();
    }

private:
    bool m_danger = false;
};

QLabel *plainLabel(const QString &text, QWidget *parent, const char *name)
{
    auto *l = new QLabel(text, parent);
    l->setObjectName(QLatin1String(name));
    l->setTextFormat(Qt::PlainText);
    l->setWordWrap(true);
    return l;
}
void setColor(QWidget *w, const QColor &c)
{
    QPalette pal = w->palette();
    pal.setColor(QPalette::WindowText, c);
    pal.setColor(QPalette::Text, c);
    w->setPalette(pal);
}
// The small capital heading above a card ("RECENT").
QLabel *sectionHeading(const QString &text, QWidget *parent, const char *name)
{
    QLabel *l = plainLabel(text, parent, name);
    QFont f = l->font();
    f.setPixelSize(11);
    f.setWeight(QFont::Medium);
    f.setCapitalization(QFont::AllUppercase);
    f.setLetterSpacing(QFont::PercentageSpacing, 106);
    l->setFont(f);
    return l;
}
QLabel *titleLabel(const QString &text, QWidget *parent, qreal pixels)
{
    auto *l = new QLabel(text, parent);
    l->setTextFormat(Qt::PlainText);
    QFont f = l->font();
    f.setPixelSize(int(pixels));
    f.setWeight(QFont::DemiBold);
    l->setFont(f);
    return l;
}
}

StatusPage::StatusPage(SyncController *controller, QWidget *parent) : QWidget(parent), m_controller(controller)
{
    onWindowColor(this);
    auto *v = new QVBoxLayout(this);
    v->setContentsMargins(32, 28, 32, 28);
    v->setSpacing(8);

    auto *row = new QHBoxLayout;
    row->setSpacing(10);
    m_mark = new QLabel(this);
    m_mark->setFixedSize(24, 24);
    m_line = titleLabel(QString(), this, 20);
    m_line->setObjectName(QStringLiteral("statusLine"));
    m_line->setWordWrap(true);
    row->addWidget(m_mark);
    row->addWidget(m_line, 1);
    v->addLayout(row);

    m_detail = plainLabel(QString(), this, "statusDetail");
    m_extra = plainLabel(QString(), this, "statusExtra");
    v->addWidget(m_detail);
    v->addWidget(m_extra);

    // What it is doing now
    m_progressBox = new QWidget(this);
    m_progressBox->setObjectName(QStringLiteral("progressBox"));
    auto *pv = new QVBoxLayout(m_progressBox);
    pv->setContentsMargins(0, 4, 0, 0);
    pv->setSpacing(6);
    m_activity = plainLabel(QString(), m_progressBox, "statusActivity");
    m_bar = new QProgressBar(m_progressBox);
    m_bar->setObjectName(QStringLiteral("statusProgress"));
    m_bar->setTextVisible(false);
    m_bar->setFixedHeight(8);
    m_bar->setRange(0, 1000);
    m_amount = plainLabel(QString(), m_progressBox, "statusAmount");
    m_current = plainLabel(QString(), m_progressBox, "statusCurrent");
    pv->addWidget(m_activity);
    pv->addWidget(m_bar);
    pv->addWidget(m_amount);
    pv->addWidget(m_current);
    v->addWidget(m_progressBox);
    v->addSpacing(8);

    auto *buttons = new QHBoxLayout;
    buttons->setSpacing(8);
    m_setup = new QPushButton(QCoreApplication::translate("jd::StatusPage", "Set Up JeffDrive"), this);
    m_setup->setObjectName(QStringLiteral("setUp"));
    connect(m_setup, &QPushButton::clicked, this, &StatusPage::setUpRequested);
    m_folder = new QPushButton(QCoreApplication::translate("jd::StatusPage", "Open Folder"), this);
    m_folder->setObjectName(QStringLiteral("openFolder"));
    connect(m_folder, &QPushButton::clicked, this, &StatusPage::openFolderRequested);
    m_pause = new QPushButton(this);
    m_pause->setObjectName(QStringLiteral("pause"));
    m_retry = new QPushButton(QCoreApplication::translate("jd::StatusPage", "Try Again"), this);
    m_retry->setObjectName(QStringLiteral("retry"));
    connect(m_retry, &QPushButton::clicked, this, &StatusPage::retryRequested);
    m_reenter = new QPushButton(QCoreApplication::translate("jd::StatusPage", "Enter the Keys Again…"), this);
    m_reenter->setObjectName(QStringLiteral("reenterKeys"));
    connect(m_reenter, &QPushButton::clicked, this, &StatusPage::reenterKeysRequested);
    buttons->addWidget(m_setup);
    buttons->addWidget(m_folder);
    buttons->addWidget(m_pause);
    buttons->addWidget(m_retry);
    buttons->addWidget(m_reenter);
    buttons->addStretch(1);
    v->addLayout(buttons);

    // The problems, then the drive's card, then Recent
    m_problems = new QVBoxLayout;
    m_problems->setSpacing(10);
    v->addSpacing(8);
    v->addLayout(m_problems);

    m_driveHeading = sectionHeading(QCoreApplication::translate("jd::StatusPage", "This drive"), this, "driveHeading");
    m_driveCard = new Card(this);
    m_driveCard->setObjectName(QStringLiteral("driveCard"));
    auto *grid = new QGridLayout(m_driveCard);
    grid->setContentsMargins(14, 12, 14, 12);
    grid->setHorizontalSpacing(12);
    grid->setVerticalSpacing(6);
    grid->setColumnMinimumWidth(0, 110);
    grid->setColumnStretch(1, 1);
    auto *folderKey = plainLabel(QCoreApplication::translate("jd::StatusPage", "Folder"), m_driveCard, "folderKey");
    auto *filesKey = plainLabel(QCoreApplication::translate("jd::StatusPage", "Files"), m_driveCard, "filesKey");
    m_folderValue = plainLabel(QString(), m_driveCard, "folderValue");
    m_filesValue = plainLabel(QString(), m_driveCard, "filesValue");
    m_muted << folderKey << filesKey;
    grid->addWidget(folderKey, 0, 0, Qt::AlignTop);
    grid->addWidget(m_folderValue, 0, 1);
    grid->addWidget(filesKey, 1, 0, Qt::AlignTop);
    grid->addWidget(m_filesValue, 1, 1);
    v->addSpacing(8);
    v->addWidget(m_driveHeading);
    v->addWidget(m_driveCard);

    m_recentHeading = sectionHeading(QCoreApplication::translate("jd::StatusPage", "Recent"), this, "recentHeading");
    m_recentCard = new Card(this);
    m_recentCard->setObjectName(QStringLiteral("recentCard"));
    m_recentList = new QVBoxLayout(m_recentCard);
    m_recentList->setContentsMargins(1, 1, 1, 1);
    m_recentList->setSpacing(0);
    v->addSpacing(8);
    v->addWidget(m_recentHeading);
    v->addWidget(m_recentCard);
    v->addStretch(1);

    m_muted << m_detail << m_extra << m_amount << m_current << m_driveHeading << m_recentHeading;

    m_timer = new QTimer(this);
    connect(m_timer, &QTimer::timeout, this, &StatusPage::tick);
    connect(controller, &SyncController::changed, this, &StatusPage::refresh);
    applyColors();
    refresh();
}

void StatusPage::applyColors()
{
    onWindowColor(this);
    for (QLabel *l : m_muted) setColor(l, jp::uiMuted());
}

void StatusPage::changeEvent(QEvent *e)
{
    QWidget::changeEvent(e);
    if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::PaletteChange) {
        if (m_applying) return;
        m_applying = true;
        applyColors();
        if (m_haveView) {   // (rows paint their own colors)
            buildRecent();
            buildProblems();
        }
        m_applying = false;
    }
}

void StatusPage::tick() { refresh(); }

void StatusPage::refresh()
{
    const SyncStatus &st = m_controller->status();
    const StatusView v = StatusModel::view(st, m_controller->now(), m_controller->folder());
    if (m_haveView && v == m_view) return;   // nothing anyone can see changed: no work, no repaint
    const StatusView old = m_view;
    const bool had = m_haveView;
    m_view = v;
    m_haveView = true;
    ++m_updates;

    if (!had || v.mark != old.mark) m_mark->setPixmap(markPixmap(v.mark, 24, devicePixelRatioF()));
    m_line->setText(v.headline);
    auto setLine = [](QLabel *l, const QString &t) {
        l->setText(t);
        l->setVisible(!t.isEmpty());
    };
    setLine(m_detail, v.detail);
    setLine(m_extra, v.extra);
    m_progressBox->setVisible(v.showProgress);
    setLine(m_activity, v.activity);
    setLine(m_amount, v.amount);
    setLine(m_current, v.current);
    if (v.permille < 0) m_bar->setRange(0, 0);
    else {
        m_bar->setRange(0, 1000);
        m_bar->setValue(v.permille);
    }

    m_setup->setVisible(v.setUpVisible);
    m_folder->setVisible(v.openFolderVisible);
    m_folder->setEnabled(v.openFolderEnabled);
    m_pause->setVisible(v.pauseVisible);
    m_retry->setVisible(v.retryVisible);
    m_reenter->setVisible(v.reenterVisible);
    if (!had || v.pauseIsResume != old.pauseIsResume) buildPauseButton(v.pauseIsResume);

    if (!had || v.problems != old.problems) buildProblems();
    m_driveHeading->setVisible(!v.folder.isEmpty());
    m_driveCard->setVisible(!v.folder.isEmpty());
    m_folderValue->setText(v.folder);
    m_filesValue->setText(v.files);
    m_filesValue->setVisible(!v.files.isEmpty());
    if (QLabel *k = m_driveCard->findChild<QLabel *>("filesKey")) k->setVisible(!v.files.isEmpty());
    if (!had || v.recent != old.recent) buildRecent();

    if (v.ticks) m_timer->start(v.fastTicks ? 1000 : 20000);
    else m_timer->stop();
}

void StatusPage::buildPauseButton(bool isResume)
{
    if (m_pause->menu()) {
        m_pause->menu()->deleteLater();
        m_pause->setMenu(nullptr);
    }
    disconnect(m_pause, &QPushButton::clicked, nullptr, nullptr);
    if (isResume) {
        m_pause->setText(QCoreApplication::translate("jd::StatusPage", "Resume Syncing"));
        connect(m_pause, &QPushButton::clicked, m_controller, &SyncController::resume);
        return;
    }
    // the same three choices as the tray menu
    m_pause->setText(QCoreApplication::translate("jd::StatusPage", "Pause Syncing"));
    auto *menu = new QMenu(m_pause);
    using Choice = SyncController::PauseChoice;
    SyncController *c = m_controller;
    connect(menu->addAction(QCoreApplication::translate("jd::StatusPage", "For 1 Hour")), &QAction::triggered, c, [c] { c->pause(Choice::OneHour); });
    connect(menu->addAction(QCoreApplication::translate("jd::StatusPage", "Until Tomorrow")), &QAction::triggered, c, [c] { c->pause(Choice::UntilTomorrow); });
    connect(menu->addAction(QCoreApplication::translate("jd::StatusPage", "Until I Resume")), &QAction::triggered, c, [c] { c->pause(Choice::UntilResumed); });
    m_pause->setMenu(menu);
}

namespace {
void clearLayout(QLayout *l)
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
}

void StatusPage::buildProblems()
{
    clearLayout(m_problems);
    for (const ProblemRow &r : m_view.problems) {
        auto *card = new Card(this);
        card->setObjectName(QStringLiteral("problemCard"));
        card->setDanger(r.needsYou);
        auto *cv = new QVBoxLayout(card);
        cv->setContentsMargins(14, 12, 14, 12);
        cv->setSpacing(6);
        QLabel *sentence = plainLabel(r.sentence, card, "problemSentence");
        QFont f = sentence->font();
        f.setWeight(QFont::DemiBold);
        sentence->setFont(f);
        cv->addWidget(sentence);
        if (!r.file.isEmpty()) {
            QLabel *file = plainLabel(r.file, card, "problemFile");
            file->setProperty("elided", false);
            file->setTextInteractionFlags(Qt::TextSelectableByMouse);
            setColor(file, jp::uiMuted());
            cv->addWidget(file);
        } else {   // (kept, so a page can tell there is none)
            QLabel *file = plainLabel(QString(), card, "problemFile");
            file->hide();
            cv->addWidget(file);
        }
        QLabel *advice = plainLabel(r.advice, card, "problemAdvice");
        cv->addWidget(advice);
        if (!r.actions.empty()) {
            auto *bh = new QHBoxLayout;
            bh->setSpacing(8);
            int n = 0;
            for (const ActionButton &a : r.actions) {
                auto *b = new QPushButton(a.label, card);
                b->setObjectName(QStringLiteral("problemAction%1").arg(n));
                b->setAutoDefault(false);
                if (n == 0) b->setProperty("primary", true);
                const RowAction action = a.action;
                const QString file = r.file;
                connect(b, &QPushButton::clicked, this, [this, action, r] { act(action, r); });
                bh->addWidget(b);
                ++n;
            }
            bh->addStretch(1);
            cv->addLayout(bh);
        }
        m_problems->addWidget(card);
    }
}

void StatusPage::act(RowAction action, const ProblemRow &row)
{
    switch (action) {
    case RowAction::None: break;
    case RowAction::TryAgain: Q_EMIT retryRequested(); break;
    case RowAction::EnterKeys: Q_EMIT reenterKeysRequested(); break;
    case RowAction::OpenFolder: {
        // a row about one file shows that file's folder; one about many (or none) shows the drive's
        const QString first = row.count > 1 ? QString() : row.file;
        if (first.isEmpty() || m_controller->folder().isEmpty()) Q_EMIT openFolderRequested();
        else Q_EMIT showInFolderRequested(m_controller->folder() + QLatin1Char('/') + first);
        break;
    }
    }
}

void StatusPage::buildRecent()
{
    clearLayout(m_recentList);
    const bool any = !m_view.recent.empty();
    m_recentHeading->setVisible(any);
    m_recentCard->setVisible(any);
    for (const RecentRow &r : m_view.recent) {
        auto *b = new QPushButton(m_recentCard);
        b->setObjectName(QStringLiteral("recentRow"));
        b->setFlat(true);
        b->setAutoDefault(false);
        b->setCursor(Qt::PointingHandCursor);
        b->setToolTip(r.name);
        auto *h = new QHBoxLayout(b);
        h->setContentsMargins(10, 7, 10, 7);
        h->setSpacing(10);
        auto label = [&](const QString &text, const char *name, bool muted) {
            auto *l = new QLabel(text, b);
            l->setObjectName(QLatin1String(name));
            l->setTextFormat(Qt::PlainText);
            l->setAttribute(Qt::WA_TransparentForMouseEvents);
            if (muted) {
                QFont f = l->font();
                f.setPixelSize(12);
                l->setFont(f);
                setColor(l, jp::uiMuted());
            }
            return l;
        };
        QLabel *name = label(r.name, "recentName", false);
        name->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);   // (a long name gives way to the other two)
        h->addWidget(name, 1);
        h->addWidget(label(r.what, "recentWhat", true));
        h->addWidget(label(r.when, "recentWhen", true));
        // (a button with no text of its own is as high as what is laid in it; the program's style sheet gives buttons a minimum
        // height of its own, so this one says its own too)
        const int height = h->sizeHint().height();
        b->setMinimumHeight(height);
        b->setStyleSheet(QStringLiteral("QPushButton { border: none; border-radius: 0; background: transparent; text-align: left; padding: 0; min-height: %2px; }"
                                        "QPushButton:hover, QPushButton:focus { background: %1; }").arg(jp::uiCardPressed().name()).arg(height));
        const QString path = r.path;
        connect(b, &QPushButton::clicked, this, [this, path] {
            if (!path.isEmpty()) Q_EMIT showInFolderRequested(path);
        });
        if (m_recentList->count() > 0) {   // a line between rows
            auto *line = new QWidget(m_recentCard);
            line->setObjectName(QStringLiteral("recentLine"));
            line->setFixedHeight(1);
            line->setAutoFillBackground(true);
            setColor(line, jp::uiLine());
            QPalette pal = line->palette();
            pal.setColor(QPalette::Window, jp::uiLine());
            line->setPalette(pal);
            m_recentList->addWidget(line);
        }
        m_recentList->addWidget(b);
    }
}

QWidget *titlePage(const QString &title, QWidget *parent)
{
    auto *page = new QWidget(parent);
    onWindowColor(page);
    auto *v = new QVBoxLayout(page);
    v->setContentsMargins(32, 28, 32, 28);
    v->addWidget(titleLabel(title, page, 20));
    v->addStretch(1);
    return page;
}

} // namespace jd
