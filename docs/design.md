# JeffDrive

JeffDrive keeps a folder the same on all of your computers, using storage you rent or run yourself. It works with any storage service that speaks the S3 protocol (the common language for storing files in "buckets," first used by Amazon and now offered by many companies and by programs you can run at home). There is no JeffDrive server and no JeffDrive account: the only things involved are your computers and your bucket.

JeffDrive is part of the JeffOffice family, but it is a separate download with its own version number. It works with no JeffOffice app installed.

This note is the design: what version 1 does, how it stores files, the order it is built in, and how each step is measured. It is a draft; nothing here is built yet.

## The decisions (November 27, 2026)

- **For one person with several computers.** Version 1 does not share folders between people. The bucket layout leaves room for that later without moving anything already stored.
- **Windows, macOS, and Linux.** The same three as the JeffOffice apps. Phones and a web page come later.
- **Files are stored in pieces.** Every file is cut into pieces, and each piece is stored under a name made from its contents (its "fingerprint"). Changing one page of a 500 MB file uploads only the pieces that changed, and two copies of the same file cost the space of one. The price is that the bucket cannot be read with other tools, so JeffDrive always includes an export tool (below), and this layout is published.
- **Encryption is on unless you turn it off.** Setup asks for a passphrase and encrypts every piece on your computer before it is uploaded. The storage company cannot read file contents, file names, or folder names. You may choose "no encryption" at setup instead.
- **Online-only files on Windows and macOS.** A file can show in the folder without taking disk space and download when you open it. Linux has no system feature for this, so on Linux you pick which folders to keep on the computer and browse the rest in a JeffDrive window.
- **History is kept 30 days, and you can change that.** Old versions of changed files and copies of deleted files can be brought back. Settings offers 7 days, 30 days, 1 year, or forever, and shows how much bucket space history uses.
- **Share links make a separate copy.** Sending someone a link uploads a whole, readable copy of that one file to a "shared" area of the bucket and gives you a link that stops working after a time you choose (7 days at most on most services). The person needs nothing installed. That copy is not encrypted, and JeffDrive says so before you share.
- **Six storage services are tested every release:** Amazon S3, Cloudflare R2, Backblaze B2, Wasabi, MinIO, and Garage (the last two are programs you run on your own server). Any other S3 service can be entered by hand.
- **Light ties to the JeffOffice apps.** When JeffDrive is installed, JeffWrite, JeffCrunch, JeffDeck, and JeffPub show a JeffDrive shortcut in Open and Save, a sync mark in the title bar, and "Version History" and "Share Link" in the File menu.
- **The icon** is the family's rounded square with a white "J" and, where the other apps have a second letter, a stack of three drives ("JD" is JeffDeck's). Its color is graphite, `#3A3D42`: the six app colors already cover the color wheel, so a neutral is the one choice that cannot be mistaken for another app. `tools/make_icon.py` draws it, as [resources/app.png](../resources/app.png).
- **Free and open source,** under the same license as the JeffOffice apps. You pay only your storage company. License: GPL version 3 with the Additional Terms (ADDITIONAL-TERMS.md), the same as JeffOffice. Every installer and package copyright file carries both files.

### Smaller choices made while writing this note

These were not asked one by one. Any of them can be overruled.

1. **Two computers change the same file before either hears of the other:** both versions are kept. The later one is saved beside the first as `Budget (changed on Laptop, 2026-11-27).xlsx`, and JeffDrive tells you. Nothing is ever merged or thrown away silently.
2. **A lost passphrase:** setup makes a recovery key (a long code) and offers to print it or save it as a file. The passphrase or the recovery key opens the drive. If both are lost, the files cannot be recovered by anyone, and setup says this in plain words before it continues.
3. **Changing the passphrase** does not upload anything again (see "Encryption" for why).
4. **The export tool** writes every file, or the whole drive as of a chosen day, to an ordinary folder. It is in the app and is also a command-line program (`drivexport`; see [Export from the command line](export.md)), so it can be used years from now even if the app's window no longer runs. The engine part (`engine/export.h`) is built, and so is the program; the app's Export page (what to export, where to, progress, and how it ended) is built on the same engine call, and runs on the sync runner's own thread beside Restore, never at the same time. It needs only the bucket and the passphrase or recovery key, and only reads: it writes nothing to the bucket and uses nothing from any computer's own records. It writes into an empty (or new) folder, checks every piece against the fingerprint the drive recorded, and can be run again on the same folder to finish a stopped export. A file that cannot be fetched is listed and skipped, and the rest are exported. It can export one folder of the drive, and the drive as of a day (the same rule as Restore to a Day).
5. **The bucket's access keys and the passphrase** are kept in the computer's own password store (the Windows Credential Manager, the macOS Keychain, the Linux Secret Service), never in a plain settings file.
6. **More than one drive** can be set up on a computer (for example "Home" and "Work"), each with its own folder and its own bucket or its own area of a bucket.
7. **JeffDrive has its own repository,** apart from the JeffOffice apps, so that a change here builds and tests only JeffDrive, and its version number and releases are its own. It is written in C++ like the apps. The engine (`engine/`) has no window and needs nothing from JeffOffice; the app's window (`app/`, step 4) uses Qt and takes the family's look, translations, and updater from the JeffOffice repository at a pinned version.
8. **A name that is a file on one computer and a folder on another:** the folder keeps the name and the file moves beside it as `Notes (changed on Laptop, 2026-11-27)`, on every computer, so nothing is lost and all computers agree.

## What version 1 does

- A JeffDrive folder on each computer. What you put in it appears on your other computers.
- A tray icon that says what JeffDrive is doing: up to date, syncing (with a count and a time left), paused, or a problem that needs you.
- Marks on files and folders in the system's file manager: synced, syncing, online-only, or a problem.
- Pause and resume. Limits on upload and download speed. An option not to sync on a metered connection or on battery.
- A list of names to leave out (for example `*.tmp`, `node_modules`, `Thumbs.db`), with sensible defaults.
  - The list belongs to one computer (Settings, Leave Out tab); it is never stored in the drive, so each computer has its own. A pattern matches one file or folder name (`*` any run of characters, `?` one character, letter case ignored; no paths, no negation, no regular expressions; at most 200 patterns of 1 to 100 bytes, and never one that would match every name). A folder whose name matches leaves out everything in it. The defaults are `*.tmp`, `~$*`, `.~lock.*#`, `Thumbs.db`, `desktop.ini`, `.DS_Store`, and `node_modules`.
  - Leaving a name out never deletes anything, anywhere. A left-out file on this disk is not uploaded and is never changed, moved, or removed by a sync, a pull, or a restore. A name added to the list later makes this computer stop looking at files already in the drive: no delete is written, and the drive and the other computers keep their copies. A drive file with a left-out name is not downloaded here, and another computer's delete or rename of it does nothing here. A folder that another computer deleted stays here while it holds left-out files. A file that was synced, then left out, then taken off the list again is still known as the version it was: if it is unchanged and the drive has a newer version, an ordinary pull updates it; if it was edited meanwhile, it is an ordinary edit of that version; if it was deleted meanwhile, nothing is deleted and the drive's file comes back down (the snapshot keeps such entries "parked" while the name is left out). A name never synced from here is treated like any new file (and an ordinary conflict if the drive has another version). A change to the list takes effect at the next pass, not in the middle of one that is running. Renaming a synced file to a left-out name is an ordinary delete of the old name; the bytes then exist only on this disk and in history. A folder that holds only left-out files and stands where the drive has a file of that name keeps that file waiting, and the runner reports it as a problem to fix. Version History and Deleted Files still list such files, but restoring one onto this disk is refused; Restore to a Day skips them in both directions and counts them. Export ignores the list. A change takes effect at the next sync, without a restart.
- Known limit of the Leave Out list: names are compared as the bytes the file system gives, so a name with composed letters and the same name written with a letter and a separate mark (as a Mac may write it) do not match each other.
- Version History for any file, and Deleted Files for any folder, each with Restore.
- "Restore the whole drive to how it was on a day," which is the remedy if a program (or ransomware) damages many files at once.
- Share Link and Stop Sharing.
- Online-only files (Windows, macOS) or a choice of folders (Linux), and a Free Up Space command.
- A "Test This Bucket" check at setup that proves the service does what JeffDrive needs before any file is uploaded.
- A running estimate of what the bucket costs per month at the service's listed prices, for the six tested services.
- Export, as described above.

### Not in version 1

Folders shared between people, phone apps, a web page for reaching files from any browser, online-only files on Linux, and copying directly between two computers on the same network. The layout below is chosen so none of these needs a new bucket format.

## How files are stored

The design rests on one rule: **no two computers ever write to the same object in the bucket.** A storage bucket has no referee. If two computers both replace the same object, one silently wins. Some services can refuse a write when the object changed since you last looked, but not all do, and they differ in the details. JeffDrive does not depend on that. Instead, everything in the bucket is one of three kinds, and each kind is safe by its nature:

| Kind | What it holds | Why two computers cannot collide |
|---|---|---|
| **Packs** | The pieces of files. Small pieces are bundled into packs of about 16 MB so that 100,000 small files are a few thousand uploads, not 100,000. | A pack's name is made from its contents. Two computers that upload the same pack upload the same bytes under the same name. |
| **Journals** | Each computer's own running list of what it did: "added this file, made of these pieces," "renamed," "deleted." | Each computer writes only under its own name (`journal/<computer>/<number>`). |
| **Shared copies** | The readable copies behind share links. | Each has a random name used once. |

A computer learns what the others did by reading their journals. Putting the journals together in order gives the current state of the drive, and also its state on any past day, which is how Version History and "restore to a day" work without any extra copies.

**Conditional writes.** A journal entry is stored with "only if absent" (`If-None-Match: *`) as a second line of defense. Storage services answer that header three ways: honored (Amazon S3, R2, Wasabi, MinIO answer 412 to a second write), ignored (Garage writes anyway), or refused (Backblaze B2 answers HTTP 501). The engine accepts all three: a refusal is learned once and never retried as an outage, and an ignoring or refusing service gets a look before the write. That is safe because only a computer itself writes under its own name; the Test This Bucket report says which of the three it saw.

**Finding out that something changed.** A bucket cannot tell a computer that something is new, so each computer asks, by default every 30 seconds while it is in use and less often when it is idle. The question is one small request per other computer ("anything after entry number 4,812?"). Storage services charge for each request, so this is designed to a budget (see the bar below). A computer it has never heard of is found by a list of the journal folders, made at most every 10 minutes while in use and once an hour when idle. A computer that joins is noticed sooner by a **roster**: a row of tiny numbered objects (`roster/00000001`, and so on), one per computer that has published, each holding only that computer's random id (never its name, and sealed like a journal on an encrypted drive). A computer adds its own the first time it publishes, at the next free number, with the same "only if absent" write, so two that join together get two numbers. Every poll also asks for the next number, one more small request (a "not there" most of the time), so every running computer notices a newcomer on its next poll, within 30 seconds while in use. The roster is only a hint, and the list above is what guarantees every computer is found. If the roster is missing, damaged, unreadable, refused, overwritten (possible on a store that ignores "only if absent"), or names a computer that has no journal, nothing breaks and no publish or poll is delayed or fails; the newcomer is simply found by the next list instead of the next poll. A name that only the roster gives is asked about for three polls and dropped if no journal appears. Entries are never removed.

**Cutting files into pieces.** Cut points are chosen from the file's own contents, not at fixed distances, so inserting a paragraph near the start of a document shifts one piece and leaves the rest matching what is already stored. Pieces average about 1 MB.

**Cleaning up.** When history older than the limit is dropped, pieces that nothing refers to any more can be deleted. This is the one dangerous step in the design: one computer might delete a piece at the moment another computer starts using it for a new file. So cleanup takes two passes at least a week apart. The first pass only writes a list of pieces that look unused. The second pass deletes a listed piece only if every computer's journal has been read since and still none refers to it. A computer that has been off for longer than the wait checks its pieces again before it trusts them.

**Reuse of local pieces.** When another computer has changed a file this computer already holds, the pull does not download the whole new version. The new version's list of pieces is compared with the list of the old version recorded for the same path, and every piece that appears in both is copied from the old file on this computer, after being read and checked against its fingerprint exactly as a downloaded piece is. A piece that fails the check (the file changed behind the program's back) is downloaded instead, and the pull goes on. The old file is only read; the new one is still built under a temporary name and moved in by the usual checks, and a file that no longer matches this computer's record is not used at all.

**Opening an online-only file** fetches only the pieces needed, in order, so a video starts playing before it has all arrived.

### Encryption

- Setup makes one random **drive key**. Every piece and every journal entry is encrypted with it, using a standard method that also detects any tampering. The encryption code comes from a widely reviewed open-source library (libsodium); JeffDrive writes none of its own.
- The drive key itself is stored in the bucket, locked twice: once by your passphrase and once by the recovery key. That is why changing the passphrase is instant: only the small locked copy of the drive key is replaced, by a new object with a new name.
- Turning a passphrase into a lock uses a deliberately slow method (Argon2id), so that guessing passphrases by machine takes years even for short ones.
- With encryption on, a piece's name is made from its contents **and** the drive key. Otherwise the storage company could check whether you hold a known file by computing its fingerprint.
- **What the storage company can still see:** how much you store, roughly how many pieces, when you sync, and from which internet address. It cannot see names, contents, folder structure, or which pieces belong to which file.
- With encryption off, pieces and journals are stored as they are. The layout is otherwise the same, and a drive can be converted either way by uploading it again.

## Online-only files

- **Windows:** the system's cloud files feature, the one File Explorer already understands. Files show a cloud mark, download when opened, and can be set to "Always keep on this device."
- **macOS:** the system's File Provider feature. The drive appears under Locations in Finder. This needs the app to be signed and approved by Apple, which the JeffOffice apps already are.
- **Linux:** choose folders to keep on the computer. Everything else is listed in the JeffDrive window, where a double-click downloads and opens a file.

This is the most expensive part of version 1 and the hardest to test, because each system's feature has its own rules and its own failure modes. It is built last (step 6), after sync is proven without it.

## Storage services

Each of the six tested services gets a setup preset (so you paste two keys and pick a region, not a server address) and runs the full test suite before every release. For MinIO and Garage, the suite runs against a copy on our own build machine. For the four companies, it runs against a small test bucket at each.

"Test This Bucket" checks, in under a minute, that the service can: store and fetch an object, fetch part of an object, list by name, upload a large object in parts, make a time-limited link, and delete. If something is missing it says which, in plain words, and what will not work.

Uploads in parts: the engine remembers its unfinished uploads by name and upload id in its own state, and never relies on listing them by prefix, because at least one service (MinIO) lists an unfinished upload only when the prefix is its whole name.

Before any service is named as supported on the website, its behavior is checked by test, not taken from its documentation.

### How many download connections a pull uses

A pull that is not told a number starts at the default (as many connections as workers, one to four) and measures what arrives. Measured on one line on Nov 29, 2026, pulling 2 GB in 16 MB packs from Amazon S3: with 4 connections the pull ran at 12 to 13 MB/s in twelve runs (about 3 MB/s per connection, whatever else changed), with 5 at 22.5 MB/s, with 8 at 32.6, and with 12 at 59.0 (99% of the plain line at 12). On Cloudflare R2 and Backblaze B2, 4 connections already gave 47 to 61 MB/s, about the whole line. So on some routes the total grows with the number of connections and on others 4 fill the line; one fixed number cannot be right for both. We do not know why a connection gets so small a share on the first route, and nothing here depends on the reason.

The rule (engine/connectiontuner.h names every constant): on a network store, with no download speed limit set, a pull that has enough packs left measures the bytes that arrive, counted as they arrive (the body callback adds to one counter) against the engine's clock. After a change of count it waits 1 second for the new connections to settle, then measures spans of at least 3 seconds; a span holds exactly the bytes of its own time. It measures the start count over two spans, adds 2 connections, and keeps the step only if two spans in a row each beat the mean of those two earlier spans by 15%. A step that does not is undone at the first span that falls short: the pull returns to the last count that helped and does not probe again. A span is dropped at the start of each pass, so the time of a sync or a snapshot between passes is never counted. It never goes above 12 connections, nor above what memory allows: each pass works out the largest fetch it plans (the real bytes of the largest pack or stretch, up to the 96 MB a pack may be) and keeps (connections + 2) x that size x 1.25 within `Options::fetchMemoryBudget` (default 384 MB: 12 connections of the largest pack a drive of 16 MB targets has, 21 MB). The count a pull starts with is never lowered by the budget. A reply is read into one buffer of the length the server announced (never more than the request allows), so a held reply costs about its own size; when the count goes down, memory is handed back to the system once the replies of the old count are gone. The result lasts for that pull only; nothing is saved. A number given explicitly is used exactly. When the count goes down, replies already held are written as before and no new reply is taken until fewer than the new count plus 2 are held.

### A request that crawls

Measured on real services on Nov 29 and 30, 2026: once in a while one request crawls while its neighbours run at full speed. On Cloudflare R2 a 1 GB pull took 243 seconds because one GET of a 16 MB pack ran at 0.1 MB/s for 239 seconds, while the other 61 gets had a median of 24.5 MB/s; another run had two gets at 0.8 MB/s for 19 and 20 seconds. On Amazon S3 one PUT of a pack ran at 2.5 MB/s for 6.7 seconds while the rest ran at 20. Nothing found why. The engine's only protection was libcurl's stall timeout (1 byte per second for 30 seconds), which a crawl never trips.

The rule (engine/straggler.h names every constant) is on rates alone, so it claims no cause. It covers a GET or a PUT of pack data (a key under `packs/`), never a small request, a journal, or a put that must not replace (`putIfAbsent`). A request is abandoned when all of these hold: it is at least 5 seconds old; at least 1 MB of it is still to come; at least two other requests of the same kind are in flight in the same store, each at least 2 seconds old (so at least three together: with fewer there is nothing to compare with); its own rate over the last 4 seconds is under one fifth of the median rate of those others over the same span; it has been abandoned fewer than 2 times already; and no speed limit is set (a limit makes every request slow on purpose). With one request in flight nothing is done: a floor that cannot misfire on a slow but healthy line could not be named, because a line that slow is a line that is just slow.

An abandoned request is closed (its connection is not returned to the idle ones) and asked again on a new connection. This is not a retry: it uses none of the store's attempts, waits for nothing, and is counted on its own (`S3Store::rescues()`, `rescues` in the publish and pull summaries, and per phase in the speed tool, which with `--speed-verbose` prints each one's age and rate when it was abandoned). A pack is named by its content, so a second PUT of it is the same object; the abandoned one never finished, so the service holds nothing of it. A GET asks again only for the bytes not yet received when the first reply was a plain byte range (a 200 or a 206) with an ETag: the new request starts 16 KB before the end of what arrived, carries the ETag in `If-Match`, and must answer 206 with the range asked for and the same ETag, and its first 16 KB must equal the last 16 KB already held; the reply is built in the same buffer, so the received part is never held twice. Anything else (no ETag, a service that ignores the range or the header, bytes that differ) drops what was received and asks for the whole range again, still without using an attempt. Whatever is built is checked as every reply is, against the fingerprint of each piece.

## Asking about the past, and bringing it back (engine/history.h)

Version History, Deleted Files, and Restore to a Day are built on `History`, which changes nothing that publish or pull write. It reads the journals a computer already holds, so a question about a path, a deleted file, or a moment costs no request; the only requests are the two that read a pack's index the first time (kept afterward in the local pack cache) and, when asked, one per distinct pack to see that it is still in the bucket. No question downloads file contents. A restore fetches the old bytes to a temporary file in the state folder, checks every piece against its fingerprint, makes the file durable, and moves it into the folder as an ordinary change that the next publish records as a new version. Nothing in history is removed or rewritten.

Choices made where this note was silent:

1. **Files that did not exist on the chosen day move to Deleted Files** when "Restore to a day" is asked to make the folder look exactly as it did then (the app asks). Each one leaves the folder only if its bytes are safe in the drive: it is exactly the version this computer last synced, or its bytes equal a version history already has. The next publish records an ordinary delete, so the file is listed in Deleted Files on every computer and can be restored from there. A file whose bytes are not safe (changed since the last sync, or never published) stays where it is, and the plan and the result count it. A link or special file at such a path is never removed, and a folder that did not exist then goes only when the removals left it empty. Without that request the files are left where they are, as before.
2. **Unpublished changes in the way are never overwritten.** If the file at the path is not the version this computer last synced, and its bytes are in no version of the path, a restore keeps them beside it as `name (changed on <this computer>, <date>)`, the same name a conflict copy gets, and the next publish records that copy as a file of its own. A file that is the synced version, or that has the bytes of some version already in history, is replaced.
3. **A restored file's modification time is the time of the restore**, so it reads as the newest edit; its executable flag is the version's.
4. **"Save a Copy As" stays inside the drive's folder.** A name that breaks the path rules, leaves the folder, or passes through a link is refused with the reason; a copy outside the folder is the export tool's job.
5. **A folder is restored file by file**, each as of its last version before it was deleted (files deleted at different times are not forced to one moment).
6. **A restore needs the disk's usual margin:** the file's size plus the larger of 1 GB or 5% of the disk, as a pull does; a file that does not fit is reported and skipped, never half-written. When the state folder is on another disk, it needs room for the temporary copy too.
7. **Retention.** Settings is to offer 7 days, 30 days, 1 year, or forever (30 days by default). The cleanup that would remove pieces after that is not built, so today every version is still there. The queries take the retention as an option and mark a version that was replaced longer ago than that as "may not be available" (with its "kept until" day), but whether its pieces can be had is always answered from the bucket (a pack that is gone or damaged is reported as such, whatever the retention says).
8. **Restoring while syncing runs** goes through `SyncRunner::runExclusive`, which runs the task on the runner's own thread between passes (a running pass is asked to stop at its next safe point, as pause does) and also works while the user has paused syncing. Stop and pause reach a running restore the same way they reach a pass.
9. **Order and moments.** A path's versions are listed in the drive's own order (the order the computers wrote them, which a wrong clock does not change) and each shows the time its computer's clock gave, while "as of" a moment goes by that stored time alone, so a version written by a computer whose clock was hours behind counts as written at the earlier time.

## The version 1 bar

JeffDrive ships as a preview when it meets every line below. Each is measured by a program.

| Measure | Bar |
|---|---|
| **Never loses a file.** A test drives 2 to 5 pretend computers through 1,000,000 random steps (add, change, rename, move, delete, go offline, come back, lose the connection mid-upload, lose power mid-write). | Every run ends with all computers holding the same files, and every version that ever finished saving is in the folder or in history |
| **Stopped at any moment.** The program is killed at each of its write points in turn, then started again. | No damaged file, no lost file, and sync resumes without uploading finished pieces again |
| **Cleanup is safe.** The random test above, with cleanup running throughout and a computer that stays off past the waiting period. | No file ever refers to a missing piece |
| **Encryption.** Every object in a test bucket is examined. | No file name, folder name, or run of file contents appears anywhere; a changed byte in any object is detected and reported |
| **First upload:** 100,000 files, 50 GB. | Limited by the connection, not by JeffDrive: at least 90% of the measured line speed; under 20,000 requests |
| **Small change to a big file:** 1 MB inserted at each of 40 places in a 1 GB file. | Under 4 MB uploaded at half the places or more; never over 9 MB. (The piece the change lands in is uploaded again whole, and a piece can be as large as 4 MB, so a fixed 4 MB limit cannot hold at every place. Measured on the first build: 2.4 to 5.7 MB.) |
| **Idle cost.** Three computers, nothing changing, for a simulated month. | Under 10 cents a month in requests at each tested company's listed prices (measured and priced in services.md, "Idle cost") |
| **Light on the computer.** A drive of 500,000 files, idle and then syncing. | Idle: no measurable processor use and under 150 MB of memory. Syncing: never more than half the processor cores unless you ask |
| **Noticing changes.** A saved file on one computer. | Starts uploading within 2 seconds; appears on another running computer within 60 seconds |
| **Online-only (Windows, macOS).** A 2 GB video opened from online-only. | Starts playing within 3 seconds on a 100 Mbit line; Free Up Space returns the disk space at once |
| **All six services.** | The whole suite passes against each |

## How a running computer keeps up

One thread, the sync runner (`engine/syncrunner.h`), keeps a folder in sync. A folder watcher (`engine/watcher.h`) tells it which paths changed and never reads a file: on Linux it asks the system (inotify, one watch per folder), and when the system has no more watches, and on Windows and macOS until their own watchers are written, it scans the tree's folder times and file sizes every 30 seconds. A changed file waits until it has been still for one second, so a program that is halfway through saving it is never uploaded; a file that changes without a rest for 30 seconds is listed as "in use" and does not hold up the others. The bucket is asked "anything new?" on the poll schedule, and a poll that finds something is followed by a pull. What the runner's own pull writes is not taken for the user's changes. After a failed request it tries again after 5 seconds, doubling up to 5 minutes, and at once when the app says the network is back. When nothing changes, the thread sleeps until the next poll (and, with the scanning watcher, the next scan).

## The order it is built in

1. **The engine with no network:** cutting, packs, journals, and putting journals together, with a folder on disk standing in for the bucket. The million-step test runs here first, because it is fastest here.

   **How the million-step test is run.** `drivesim` (in `tests/sim/`) is one run: a seed, 2 to 5 pretend computers sharing one in-memory bucket, and a number of random steps. `tools/sim.sh` runs many seeds side by side (by default 200 seeds of 5,000 steps) and exits non-zero if any seed fails. Every few hundred steps, and at the end, the run brings every computer back, lets them sync until two rounds change nothing, and then checks that all folders are identical, that the drive state equals the folders, that every version that finished saving is in the folder or in history, that every piece a journal names can be read back, that no temporary file is left, that a further sync writes nothing, and that a new computer joining gets the same folder. A failure prints the seed, the step, and the last 40 steps, and the same seed replays it exactly: the simulation gives the engine a pretend clock (far in the future, one second a step, so no file counts as changed just now) and a random stream made from the seed (libsodium's `randombytes`, for nonces and new computer ids), and `tools/sim.sh --replay-check` runs four seeds twice and compares the summary lines, which include a hash of every byte of the bucket. About half of the seeds run an encrypted drive, with one key shared by all computers; their extra faults are a sealed batch copied into another journal folder, an unsealed batch that deletes a real file, and a flipped bit in a sealed batch or a pack's index, and each check of the whole drive also looks through every object of the bucket for any file, folder, or computer name the seed used. The simulation switches off the real flush-to-disk calls through one test switch (`setDurableCalls` in `engine/platform.h`): it models a power cut by destroying the program at chosen points, never by losing unflushed writes, so the flushes would only cost time. The engine never switches them off.
2. **Encryption,** including the recovery key and the passphrase change.
3. **Real buckets:** the six services, "Test This Bucket," resuming interrupted uploads, and the request budget (parallel transfers, speed limits, pause, and a proxy option are in).
4. **The app:** setup, the tray icon, Settings, Version History, Deleted Files, restore to a day, Export, and cleanup.
5. **Share links,** file manager marks, and the ties in the four JeffOffice apps.
6. **Online-only files** on Windows, then macOS, and folder choice on Linux.
7. **Preview release.** Before the preview release: bundle Qt's third-party notices for the modules shipped (About page, manifest 'notices: pending').

   **Known limit, to fix before the first beta:** a computer that lost its local records can bring back a file that was deleted meanwhile, if its copy has the same bytes as the deleted version. The fix needs each computer to remember the deletes it has applied, and a restore to name the delete it undoes.

## Open questions

- **The name.** "JeffDrive" needs the same trademark check the other app names had.
- **Which S3 features each of the six services really has** (parts of an object, large uploads in parts, link lifetimes). Checked by test in step 3; the design above deliberately needs only the most basic ones.
- **Very large drives.** Putting journals together is fast for hundreds of thousands of files. For many millions, computers will need to write an occasional summary so a new computer does not read years of journals. The format reserves a place for this; it is not built in version 1 unless the tests show the need.
- **Files that are open and changing constantly** (a mail program's database, a virtual machine's disk). Version 1 waits until such a file has been still for a few seconds, and the default leave-out list covers the common cases.
