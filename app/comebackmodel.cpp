#include "comebackmodel.h"

#include <QFile>
#include <QMetaObject>

#include <utility>

namespace jd {

bool moveFileToTrash(const std::filesystem::path &file)
{
    return QFile::moveToTrash(QString::fromStdString(file.u8string()));
}

ComebackModel::ComebackModel(ComebackBackend *backend, QObject *parent) : QObject(parent), m_backend(backend)
{
    qRegisterMetaType<jd::ChoiceAnswer>();
}

ComebackModel::~ComebackModel()
{
    if (m_thread.joinable()) m_thread.join();
}

void ComebackModel::setAwaiting(const QStringList &paths)
{
    if (paths == m_awaiting) return;
    bool news = false;
    for (const QString &p : paths) news = news || !m_awaiting.contains(p);
    m_awaiting = paths;
    if (m_awaiting.isEmpty()) m_failures.clear();   // (nothing is left to explain)
    Q_EMIT awaitingChanged();
    Q_EMIT issuesChanged();
    if (news) Q_EMIT noticeWanted();
}

void ComebackModel::setNotBackedUp(const QStringList &paths, const QString &reason)
{
    if (paths == m_unsure && reason == m_unsureReason) return;
    m_unsure = paths;
    m_unsureReason = reason;
    Q_EMIT issuesChanged();
}

std::vector<Issue> ComebackModel::issues() const
{
    std::vector<Issue> out;
    for (const QString &p : m_awaiting) {
        Issue i;
        i.kind = IssueKind::AwaitingChoice;
        i.path = p;
        i.count = m_awaiting.size();
        out.push_back(i);
    }
    for (const ChoiceFailure &f : m_failures) {
        Issue i;
        i.kind = IssueKind::ChoiceFailed;
        i.path = f.path;
        i.otherPath = f.sentence;
        i.count = m_failures.size();
        out.push_back(i);
    }
    for (const QString &p : m_unsure) {
        Issue i;
        i.kind = IssueKind::HeldUnsure;
        i.path = p;
        i.otherPath = m_unsureReason;
        i.count = m_unsure.size();
        out.push_back(i);
    }
    return out;
}

void ComebackModel::deleteHere() { answer(false); }
void ComebackModel::keepAsCopies() { answer(true); }

void ComebackModel::reopen()
{
    if (!m_awaiting.isEmpty()) Q_EMIT noticeWanted();
}

void ComebackModel::dismissFailures()
{
    if (m_failures.isEmpty()) return;
    m_failures.clear();
    Q_EMIT issuesChanged();
}

void ComebackModel::answer(bool keep)
{
    if (m_busy || m_awaiting.isEmpty()) return;
    if (!m_backend) {
        QMetaObject::invokeMethod(this, [this] {
            ChoiceAnswer a;
            a.ran = false;
            Q_EMIT answered(a);
        }, Qt::QueuedConnection);
        return;
    }
    if (m_thread.joinable()) m_thread.join();
    m_busy = true;
    Q_EMIT busyChanged();
    const QStringList paths = m_awaiting;
    ComebackBackend *backend = m_backend;
    m_thread = std::thread([this, backend, paths, keep] {
        ChoiceAnswer a = keep ? backend->keepAsCopies(paths) : backend->deleteHere(paths);
        QMetaObject::invokeMethod(this, [this, keep, a = std::move(a)] {
            m_busy = false;
            Q_EMIT busyChanged();
            m_failures = keep ? QList<ChoiceFailure>() : a.failed;   // (the card says "could not be deleted": nothing is said of a keep that did not happen, the files still wait)
            Q_EMIT issuesChanged();
            Q_EMIT answered(a);
        }, Qt::QueuedConnection);
    });
}

} // namespace jd
