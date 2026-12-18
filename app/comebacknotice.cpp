#include "comebacknotice.h"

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
    auto *h = new QHBoxLayout;
    h->addStretch(1);
    h->addWidget(m_delete);
    h->addWidget(m_keep);
    v->addLayout(h);
    setPaths({});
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
        return say("A file on this computer was deleted from the drive earlier. This computer had lost track of the folder, so it still has a copy. Delete it here too, or keep it as a copy in the drive?");
    return say("Some files on this computer were deleted from the drive earlier. This computer had lost track of the folder, so it still has copies. Delete them here too, or keep them as copies in the drive?");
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

} // namespace jd
