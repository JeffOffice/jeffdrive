#include "syncstatus.h"

#include <QCoreApplication>

#include <algorithm>

namespace jd {

namespace {

// "1 file" or "214 files": the number as the locale writes it, then the noun
// in the form that fits it.
QString fileCountText(qint64 n, const QLocale &locale)
{
    const QString num = locale.toString(n);
    return n == 1 ? QCoreApplication::translate("jd::SyncStatus", "%1 file").arg(num)
                  : QCoreApplication::translate("jd::SyncStatus", "%1 files").arg(num);
}

} // namespace

QString timeLeftText(qint64 seconds, const QLocale &locale)
{
    if (seconds < 60) return QCoreApplication::translate("jd::SyncStatus", "less than a minute");
    seconds = std::min<qint64>(seconds, Q_INT64_C(1) << 60);   // (so that the sums below cannot overflow)
    const qint64 minutes = (seconds + 30) / 60;   // 90 s is 2 minutes
    if (minutes < 60) {
        const QString num = locale.toString(minutes);
        return minutes == 1 ? QCoreApplication::translate("jd::SyncStatus", "about %1 minute").arg(num)
                            : QCoreApplication::translate("jd::SyncStatus", "about %1 minutes").arg(num);
    }
    const qint64 hours = (seconds + 1800) / 3600;  // 59.5 minutes is 1 hour (never 0 here: 59.5 minutes is 3570 s)
    const QString num = locale.toString(hours);
    return hours == 1 ? QCoreApplication::translate("jd::SyncStatus", "about %1 hour").arg(num)
                      : QCoreApplication::translate("jd::SyncStatus", "about %1 hours").arg(num);
}

bool SyncStatus::operator==(const SyncStatus &o) const
{
    return state == o.state && setUp == o.setUp && fileCount == o.fileCount && filesLeft == o.filesLeft && bytesLeft == o.bytesLeft &&
           leftIsEstimate == o.leftIsEstimate && secondsLeft == o.secondsLeft && problemCount == o.problemCount && pausedUntil == o.pausedUntil &&
           reason == o.reason && uploading == o.uploading && filesTotal == o.filesTotal && bytesTotal == o.bytesTotal && filesDone == o.filesDone && bytesDone == o.bytesDone &&
           currentFile == o.currentFile && lastFile == o.lastFile && lastFileKind == o.lastFileKind && heldByApp == o.heldByApp && heldReason == o.heldReason &&
           lastChecked == o.lastChecked && notConnectedSince == o.notConnectedSince && retryAt == o.retryAt && issues == o.issues && recent == o.recent &&
           keysMissing == o.keysMissing && restoring == o.restoring && exporting == o.exporting;
}

QString SyncStatus::sentence(const QLocale &locale) const
{
        if (!setUp) return QCoreApplication::translate("jd::SyncStatus", "JeffDrive is not set up yet");
    const QString dot = QStringLiteral(" · ");
    switch (state) {
    case State::UpToDate:
        return QCoreApplication::translate("jd::SyncStatus", "Up to date") + dot + fileCountText(fileCount, locale);
    case State::Syncing: {
        if (restoring && exporting) return QCoreApplication::translate("jd::SyncStatus", "Exporting…");
        if (restoring) return QCoreApplication::translate("jd::SyncStatus", "Restoring…");
        QString s = QCoreApplication::translate("jd::SyncStatus", "Syncing");
        if (filesLeft > 0) s += QLatin1Char(' ') + fileCountText(filesLeft, locale);
        if (secondsLeft >= 0) s += dot + QCoreApplication::translate("jd::SyncStatus", "%1 left").arg(timeLeftText(secondsLeft, locale));
        return s;
    }
    case State::Paused:
        return QCoreApplication::translate("jd::SyncStatus", "Paused");
    case State::NeedsYou: {
        const int n = problemCount < 1 ? 1 : problemCount;
        const QString num = locale.toString(n);
        return n == 1 ? QCoreApplication::translate("jd::SyncStatus", "%1 problem needs you").arg(num)
                      : QCoreApplication::translate("jd::SyncStatus", "%1 problems need you").arg(num);
    }
    case State::NotConnected:
        return QCoreApplication::translate("jd::SyncStatus", "Not connected");
    case State::Starting:
        return QCoreApplication::translate("jd::SyncStatus", "Starting JeffDrive");
    case State::CannotStart:
        return QCoreApplication::translate("jd::SyncStatus", "JeffDrive could not start");
    }
    return {};
}

QString SyncStatus::headline(const QLocale &locale) const
{
    if (setUp && state == State::UpToDate) return QCoreApplication::translate("jd::SyncStatus", "Everything is up to date");
    return sentence(locale);
}

QString SyncStatus::detail(const QDateTime &now, const QLocale &locale) const
{
    if (setUp && state == State::NotConnected) return QCoreApplication::translate("jd::SyncStatus", "JeffDrive will sync when the connection is back.");
    if (setUp && state == State::CannotStart) return reason;
    if (state != State::Paused || !pausedUntil.isValid()) return {};
    const QString time = locale.toString(pausedUntil.time(), QLocale::ShortFormat);
    if (pausedUntil.date() == now.date())
        return QCoreApplication::translate("jd::SyncStatus", "Resumes at %1").arg(time);
    return QCoreApplication::translate("jd::SyncStatus", "Resumes %1 at %2").arg(locale.toString(pausedUntil.date(), QLocale::LongFormat), time);
}

} // namespace jd
