#pragma once
// The notice "Two versions of a file were kept": collects the conflict copies that appear during a sync and says them once, a moment
// after the last one. Names are shown as plain text (they come from the drive).

#include <QList>
#include <QMetaType>
#include <QObject>
#include <QString>

class QTimer;

namespace jd {

// A file that was changed in two places: the name of the copy that was saved, and of the file it is the other version of.
struct ConflictCopy {
    QString copy, original;
    bool operator==(const ConflictCopy &o) const { return copy == o.copy && original == o.original; }
};

} // namespace jd
Q_DECLARE_METATYPE(jd::ConflictCopy)
namespace jd {

class ConflictNotice : public QObject {
    Q_OBJECT
public:
    // `quietMs`: how long with no new copy before the notice goes.
    explicit ConflictNotice(int quietMs = 1500, QObject *parent = nullptr);
    // New copies (ignored while the notice is switched off).
    void add(const QList<ConflictCopy> &copies);
    void setEnabled(bool on);
    void setQuietMs(int ms);
    bool enabled() const { return m_enabled; }
    // The words of a notice for these copies (at least one).
    static QString title(const QList<ConflictCopy> &copies);
    static QString text(const QList<ConflictCopy> &copies);

Q_SIGNALS:
    void noticeReady(const QString &title, const QString &text);

private:
    void fire();
    QTimer *m_timer;
    QList<ConflictCopy> m_pending;
    bool m_enabled = true;
};

} // namespace jd
