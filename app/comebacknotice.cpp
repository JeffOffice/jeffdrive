#include "comebacknotice.h"

#include "comebackmodel.h"

#include <QCoreApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QPushButton>
#include <QVBoxLayout>

namespace jd {

namespace {
QString say(const char *text) { return QCoreApplication::translate("jd::ComebackNotice", text); }
}

ComebackNotice::ComebackNotice(QWidget *parent) : QDialog(parent)
{
    setObjectName("comebackNotice");
    setModal(false);
    setMinimumWidth(460);
    m_text = new QLabel(this);
    m_text->setObjectName("comebackText");
    m_text->setWordWrap(true);
    m_text->setTextFormat(Qt::PlainText);
    m_files = new QLabel(this);
    m_files->setObjectName("comebackFiles");
    m_files->setTextFormat(Qt::PlainText);   // (names come from the drive)
    m_files->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_busy = new QLabel(say("Working on your last answer…"), this);
    m_busy->setObjectName("comebackBusy");
    m_busy->setWordWrap(true);
    m_busy->hide();
    m_delete = new QPushButton(say("Delete Here"), this);
    m_keep = new QPushButton(say("Keep as Copies"), this);
    m_delete->setObjectName("comebackDelete");
    m_keep->setObjectName("comebackKeep");
    // No default: a person who presses Enter has not chosen. (One of them being the default is what a dialog does unless told not to.)
    for (QPushButton *b : {m_delete, m_keep}) {
        b->setAutoDefault(false);
        b->setDefault(false);
    }
    connect(m_delete, &QPushButton::clicked, this, [this] {
        Q_EMIT deleteHereChosen();
        accept();
    });
    connect(m_keep, &QPushButton::clicked, this, [this] {
        Q_EMIT keepChosen();
        accept();
    });
    auto *v = new QVBoxLayout(this);
    v->addWidget(m_text);
    v->addWidget(m_files);
    v->addWidget(m_busy);
    auto *h = new QHBoxLayout;
    h->addStretch(1);
    h->addWidget(m_delete);
    h->addWidget(m_keep);
    v->addLayout(h);
    setPaths({});
}

void ComebackNotice::setBusy(bool busy)
{
    m_busy->setVisible(busy);
    m_delete->setEnabled(!busy);
    m_keep->setEnabled(!busy);
}

void ComebackNotice::setPaths(const QStringList &paths)
{
    m_paths = paths;
    const int n = int(paths.size());
    setWindowTitle(title(n));
    m_text->setText(text(n));
    m_files->setText(listText(paths, locale()));
}

QString ComebackNotice::title(int count)
{
    return count == 1 ? say("A Deleted File Is Still Here") : say("Deleted Files Are Still Here");
}

QString ComebackNotice::text(int count)
{
    if (count == 1)
        return say("A file on this computer was deleted from the drive earlier. This computer had lost track of the folder, so it still has a copy. Delete it here too, or keep it as a copy in the drive? Delete Here moves it to the Trash.");
    return say("Some files on this computer were deleted from the drive earlier. This computer had lost track of the folder, so it still has copies. Delete them here too, or keep them as copies in the drive? Delete Here moves them to the Trash.");
}

QString ComebackNotice::listText(const QStringList &paths, const QLocale &locale)
{
    QStringList lines = paths.mid(0, kShown);
    if (paths.size() > kShown) lines << say("and %1 more").arg(locale.toString(qint64(paths.size() - kShown)));
    return lines.join(QLatin1Char('\n'));
}

void ComebackNotice::reject()
{
    const bool wasOpen = isVisible();
    QDialog::reject();
    if (wasOpen) Q_EMIT decideLater();
}

ComebackNoticeHost::ComebackNoticeHost(ComebackModel *model, QWidget *parent) : QObject(nullptr), m_model(model), m_notice(new ComebackNotice(parent)), m_parent(parent)
{
    // (the notice goes with its window; these are called only while it is there)
    connect(model, &ComebackModel::noticeWanted, this, [this] {
        if (!m_notice) return;
        // Over the main window while that is up; a window of its own when it is hidden to the tray (a child of a hidden window is hidden with it).
        QWidget *over = m_parent && m_parent->isVisible() && !m_parent->isMinimized() ? m_parent.data() : nullptr;
        if (m_notice->parentWidget() != over) {
            const bool wasShown = m_notice->isVisible();
            m_notice->setParent(over, m_notice->windowFlags());
            if (wasShown) m_notice->show();
        }
        m_notice->setPaths(m_model->awaiting());
        m_notice->setBusy(m_model->busy());
        m_notice->show();
        m_notice->raise();
        m_notice->activateWindow();
    });
    connect(model, &ComebackModel::busyChanged, this, [this] {
        if (m_notice) m_notice->setBusy(m_model->busy());
    });
    connect(model, &ComebackModel::awaitingChanged, this, [this] {
        if (!m_notice) return;
        if (m_model->awaiting().isEmpty()) m_notice->hide();   // (answered, or gone: not "decide later")
        else if (m_notice->isVisible()) m_notice->setPaths(m_model->awaiting());
    });
    connect(m_notice, &ComebackNotice::deleteHereChosen, model, &ComebackModel::deleteHere);
    connect(m_notice, &ComebackNotice::keepChosen, model, &ComebackModel::keepAsCopies);
}

ComebackNoticeHost::~ComebackNoticeHost() { delete m_notice.data(); }   // (a window that is gone first took it along)

} // namespace jd
