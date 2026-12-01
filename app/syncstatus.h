#pragma once
// What JeffDrive is doing, as the tray menu and the Status page say it. Plain
// data and one function that words it: no widgets, no clock, no files.

#include <QDateTime>
#include <QLocale>
#include <QString>

namespace jd {

struct SyncStatus {
    // Starting: the drive's keys are being fetched from the password store (the window is already up). CannotStart: they could not
    // be (the store is locked and stayed so, or is not there); `reason` says why, and the person can try again.
    enum class State { UpToDate, Syncing, Paused, NeedsYou, NotConnected, Starting, CannotStart };

    State state = State::UpToDate;
    bool setUp = false;          // a drive is set up on this computer
    qint64 fileCount = 0;        // files in the drive (up to date)
    qint64 filesLeft = 0;        // files still to send or fetch (syncing)
    qint64 bytesLeft = 0;        // bytes still to send or fetch
    bool leftIsEstimate = false; // the counts above are a guess (a scan has not finished counting)
    qint64 secondsLeft = -1;     // negative: not known yet
    int problemCount = 0;        // things that need the person (needs you)
    QDateTime pausedUntil;       // invalid: until the person resumes
    QString reason;              // CannotStart: the plain sentence about why
    bool keysMissing = false;    // CannotStart: the settings name a drive but its keys are gone from the password store (they can be typed again)

    // With no drive set up: "JeffDrive is not set up yet". Otherwise
    // "Up to date · 12,480 files", "Syncing 214 files · about 6 minutes left",
    // "Paused", "1 problem needs you", "Not connected". Numbers are grouped
    // as `locale` does it.
    QString sentence(const QLocale &locale = QLocale()) const;
    // The big line of the Status page: "Everything is up to date" for an up-to-date drive, otherwise the tray's sentence.
    QString headline(const QLocale &locale = QLocale()) const;
    // The second line of the Status page: when a pause ends ("Resumes at
    // 3:42 PM"); empty when there is nothing more to say.
    QString detail(const QDateTime &now, const QLocale &locale = QLocale()) const;
    // The tray shows these two as the paused look, but only Paused is a pause
    // the person can end with Resume Syncing.
    bool canRetry() const { return setUp && state == State::CannotStart; }
    bool looksPaused() const { return state == State::Paused || state == State::NotConnected; }
};

// "less than a minute", "about 6 minutes", "about 1 hour", "about 3 hours".
QString timeLeftText(qint64 seconds, const QLocale &locale = QLocale());

} // namespace jd
