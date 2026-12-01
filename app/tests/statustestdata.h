#pragma once
// Fake statuses the Status page tests and pictures share (fake values only).

#include "statusmodel.h"
#include "synccontroller.h"

#include <QDateTime>
#include <QLabel>
#include <QPushButton>

using jd::Issue;
using jd::IssueKind;
using jd::RecentEntry;
using jd::SyncStatus;
using S = jd::SyncStatus::State;

namespace jdtest {
inline const QLocale en(QLocale::English, QLocale::UnitedStates);
inline const QString kFolder = QStringLiteral("/home/alex/JeffDrive");

inline QDateTime fixedNow() { return QDateTime(QDate(2026, 11, 30), QTime(14, 20)); }

inline SyncStatus make(S state)
{
    SyncStatus s;
    s.setUp = true;
    s.state = state;
    s.fileCount = 12480;
    return s;
}
inline Issue issue(IssueKind k, const QString &path = QString(), qint64 count = 0, const QString &other = QString())
{
    Issue i;
    i.kind = k;
    i.path = path;
    i.count = count;
    i.otherPath = other;
    return i;
}
inline RecentEntry entry(const QString &p, RecentEntry::Kind k, bool here, const QString &by, const QDateTime &at)
{
    RecentEntry e;
    e.path = p;
    e.kind = k;
    e.here = here;
    e.computer = by;
    e.at = at;
    return e;
}
inline QLabel *label(QWidget *w, const char *name) { return w->findChild<QLabel *>(QLatin1String(name)); }
inline QPushButton *button(QWidget *w, const char *name) { return w->findChild<QPushButton *>(QLatin1String(name)); }
// shown as the page shows it: visible text, or empty when hidden
inline QString shown(QWidget *page, const char *name)
{
    QLabel *l = label(page, name);
    return l && l->isVisibleTo(page) ? l->text() : QString();
}

// The statuses the pictures and the tests both use (fake values only).
inline SyncStatus syncingUp()
{
    SyncStatus s = make(S::Syncing);
    s.uploading = true;
    s.filesTotal = 214;
    s.filesLeft = 191;
    s.filesDone = 23;
    s.bytesTotal = 3565158;
    s.bytesLeft = 3565158 - 1258291;
    s.bytesDone = 1258291;
    s.lastFile = "Budget 2026.xlsx";
    return s;
}
inline QList<RecentEntry> sampleRecent()
{
    const QDate d = fixedNow().date();
    return {entry("Budget 2026.xlsx", RecentEntry::Changed, false, "Laptop", QDateTime(d, QTime(10, 42))),
            entry("Letters/Zoning appeal.docx", RecentEntry::Added, true, QString(), QDateTime(d, QTime(9, 15))),
            entry("Trip photos/IMG_0412.jpg", RecentEntry::Deleted, false, "Laptop", fixedNow().addDays(-1))};
}
} // namespace jdtest
