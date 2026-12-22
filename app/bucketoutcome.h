#pragma once
// What "Test This Bucket" tells the person, as plain data (no engine headers, so a screen or the setup model can hold it).

#include "storagepresets.h"

#include <QList>
#include <QString>
#include <QStringList>

namespace jd {

struct BucketRow {
    enum class Kind { Ok, Note, Problem, NotRun };
    Kind kind = Kind::NotRun;
    QString id;          // the engine's check id for a row of the full list; empty for a summary row
    QString text;        // what happened, in plain words
    QString whatToDo;    // what to change or try (empty when nothing is needed)
    QString detail;      // the engine's own sentence, for the log
};

struct BucketOutcome {
    bool cancelled = false;
    bool usable = false;
    bool warning = false;                  // usable, with something that works differently or not at all
    bool conditionalWritesHonored = false;
    bool cleanupAvailable = false;         // the engine's test said cleanup of old versions may run on this bucket
    bool leftBehind = false;               // a test file may still be in the bucket (after the clean-up and the sweep both tried)
    QString leftover;                      // when leftBehind: the plain sentence saying what may be left and the folder it is in
    QString headline;                      // "This bucket works with JeffDrive" or "This bucket cannot be used yet"
    QString whatToDo;                      // for a bucket that cannot be used: the first thing to change
    QList<BucketRow> groups;               // the rows the Test screen shows (three, then any notes)
    QList<BucketRow> all;                  // "Show all checks": one row per check
    QStringList reportLines;               // the engine's own report, one line per check (holds no key and no address)
};

// One run: where, with what keys, and the name of the company to say ("Cloudflare"; empty for a server of the person's own).
struct BucketRequest {
    StorageSettings settings;
    QString prefix;      // the drive's own area of the bucket ("" for none)
    QString company;
};

} // namespace jd
