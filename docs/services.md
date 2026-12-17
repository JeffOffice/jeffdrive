# Storage services

What JeffDrive's S3 client (`engine/s3store.*`) has been run against, how each of the six services is addressed, and what was found. "Tested here" means `tools/bucket-test.sh` ran the whole conformance program (`tests/drivebucket.cpp`) against a real server on a development computer. The hosted services need an account and a small test bucket; Cloudflare R2 has been run (Nov 28 2026, `tools/bucket-test.sh hosted`), Amazon S3, Wasabi, and Backblaze B2 were run on Nov 29 (table below), and MinIO's current edition ran locally the same day. Anything in the table that comes from a service's own documentation, not from a run, says so.

| Service | Tested here | Addressing | Region rule | Conditional put (`If-None-Match: *`) | Oddities |
|---|---|---|---|---|---|
| Amazon S3 | **Yes** (`us-east-1`): bucket test 15 of 15, full engine test passed (146 s) | Bucket-name (`bucket.s3.<region>.amazonaws.com`) is the current form; path-style still works for existing buckets | The bucket's own region, signed into every request; a wrong one gets a redirect, which JeffDrive refuses to follow and reports | **Honored** | A request for a missing key answers 403, not 404, when the key has no permission to list the bucket; a bucket name with dots fails the certificate check in bucket-name form, so those use path-style |
| Cloudflare R2 | **Yes**, Nov 28 2026, a bucket-scoped key, all 609 checks pass (`tools/bucket-test.sh hosted`) | Path-style tested (`<account>.r2.cloudflarestorage.com/<bucket>/<key>`); the bucket-name form was not | `auto` only. `us-east-1` is accepted as an alias; any other name (`eu-west-1`) is refused with 400 `InvalidRegionName` ("Must be one of: wnam, enam, weur, eeur, apac, oc, auto") | **Honored** (the second `If-None-Match: *` write answers 412) | Parts and time-limited links work. A missing key answers 404. A list sends a key after the keys that begin with it (`k1` after `k14`); `S3Store` sorts it. An expired link answers 403 (Garage: 400). A bucket that does not exist answers 403 `AccessDenied` to a key limited to one bucket, so it looks like a missing permission. Details below |
| Backblaze B2 | **Partly** (`us-west-001`): bucket test 14 of 15; the first full engine run (Nov 29) stopped on the conditional put (25 of 560 checks failed) because the service refuses the header; fixed in the engine; hosted rerun pending | Both | Taken from the endpoint (`s3.<region>.backblazeb2.com`, for example `us-west-004`) | **Refused**: any write with `If-None-Match: *` answers HTTP 501 `NotImplemented`. `S3Store` learns this from the first refusal (no retries), remembers it, and from then on looks first and writes without the header, as for Garage | Application keys are limited to one bucket or all of them; the preset must say which. A delete through the S3 interface only hides a file: every old version is kept and billed unless the bucket's Lifecycle Settings are "Keep only the last version of the file", and JeffDrive's setup should tell B2 users to choose that |
| Wasabi | **Yes** (`us-east-1`): bucket test 15 of 15; full engine test passed (609 checks, 208 s) | Both | The bucket's region, in the endpoint (`s3.<region>.wasabisys.com`) | **Honored** | Charges a 90-day minimum for every object, so "history kept N days" has a price floor there. JeffDrive replaces small record files as it runs, so replaced files keep costing for 90 days |
| MinIO | **Yes**, Nov 29 2026, current edition (AIStor) with a free license: bucket test 15 of 15, full conformance run passes (see below) | Path-style; bucket-name form only if the server is told its domain | `us-east-1` unless the server is set otherwise | **Honored** | The community edition is archived; the current edition needs a license file. It lists an unfinished upload only by its whole name, not by a prefix |
| Garage | **Yes**, v2.6.0, all 609 checks pass | Path-style, or bucket-name form if the server has a root domain set | Whatever the server's `s3_region` says (`garage` in its examples) | **Not honored**: a second `If-None-Match: *` write silently replaces the first (tested, and the server's PutObject code has no such check) | A suffix range on an empty object answers 206 with the range `0-18446744073709551615/0`; JeffDrive reads that as an empty object |

## What the Garage run measured

Garage 2.6.0 in docker on the same computer (127.0.0.1, plain http, one node, data on a RAM disk), driven by `drivebucket` through `S3Store` over libcurl:

- Round trips of 12 awkward keys (spaces, `+`, `%`, `&=?#`, `~`, accents, an euro sign, an emoji, 200-byte parts): all pass, with get, range, tail, exists, and delete.
- 5,000 keys put one by one in about 4 s; one list of all 5,000 (5 pages) in 0.1 s; a list that starts after a given key, a short limit, and a prefix inside the pile are all right.
- A 64 MB object: put 0.7 to 0.9 s, get 0.2 to 0.3 s, then a 4 MB range from the middle and a 1,000-byte tail match.
- Read-after-write and list-after-write held on all 25 rounds, including overwrites and deletes.
- Two computers on one encrypted drive plus a third that joins later end with identical folders, one conflict copy, and no file or folder name anywhere in the bucket's key names.
- A wrong secret gives "access refused"; a missing bucket gives a plain "bucket does not exist" error.

These numbers come from loopback and a RAM disk, so they say nothing about the speed of a real service; they show that the client itself is not the slow part.

## What the Cloudflare R2 run found

Run on Nov 28 2026 from a home line (one run, one line: the timings below say nothing about R2's speed elsewhere), with `tools/bucket-test.sh hosted <env file>`: the default conformance and then `--test`, all under one fresh prefix (`jeffdrive-test-<UTC time>-<16 hex>/`) that is removed at the end, even after a failure, along with any unfinished part upload. The key could reach one bucket. The first run found a real problem (the list order, below) and failed 17 of 609 checks; the second, after the fix, passed all 609 and `--test` ("This bucket works with JeffDrive"), in 238 s with a load average of 25 to 37 (the second run's own 64 MB and list times are in the table).

| What | One run on one home line |
|---|---|
| 64 MB object, put | 1.66 s (39 MB/s) in the first run, 2.46 s (26 MB/s) in the second |
| 64 MB object, get | 1.35 s (48 MB/s), then 1.70 s (38 MB/s) |
| One list of 5,000 keys (5 pages) | 0.97 s, then 0.96 s |
| 5,000 single puts | 804 s one after the other (160 ms each); 105 s from eight threads |
| Test This Bucket | 5.7 s; every check passed, including conditional put, parts, links, and the missing key |

- **Request counts.** The program counts requests on the bucket and on memory for the polling, restart, and catch-up rounds, and asserts that they agree (an idle poll is one range or tail request, a restart with nothing new one list, five new packs one list and 18 ranges or tails). All of those lines are the same on R2 as on Garage and the in-memory store. The two computers' whole run made 10,414 requests on R2 and 10,413 on Garage; I did not chase the one request.
- **Conditional put** is honored on R2, so `probeConditionalPut` says so and `putIfAbsent` is a single request.
- **List order.** R2 lists a key after the keys that begin with it: `k0, k10, k11, k1, k2`. `S3Store` refused that as out of order, so the 25 list-after-write rounds with `raw/k10` and up failed. A key that is a prefix of the one before it is now accepted, the finished list is sorted into byte order for the caller, and a key twice is still refused (`s3_list_in_the_order_cloudflare_r2_sends_it`). The engine's own keys are fixed-width and never begin with each other, so nothing there depended on the order. A list that starts after a key (`start-after`) follows R2's order too; the engine does not use it with keys of unequal length.
- **Consistency.** Read-after-write, list-after-write, and overwrite-then-read all held on R2 (a 15-put probe of the time between a put and a list that shows it gave 0 polls of 100 ms each time).
- **Links.** A link with its signature changed answers 403; a 2-second link answers 200 at once and 403 four seconds later.

### The six set-up mistakes, made on purpose against R2

Each wrong input was made inside the test's own shell from the right one and never printed (`drivebucket --mistakes`). The sentence is the one Test This Bucket shows.

| Mistake | R2 answered | Sentence before | Right? | Sentence now |
|---|---|---|---|---|
| Wrong secret key | 403 `SignatureDoesNotMatch` | "The service refused the secret key..." | Yes | unchanged |
| Wrong access key id | 401 `Unauthorized` (not Amazon's `InvalidAccessKeyId`) | "The service refused the request. Check the access key, the secret key, and that the key may use this bucket." | Close but vague | "The service does not know this access key. Check that the access key ID was copied exactly." |
| A bucket that does not exist | 403 `AccessDenied` (the key is limited to one bucket, so R2 cannot say "no such bucket") | "This key is not allowed to list the files in the bucket..." | Half: it never mentioned the name | the same sentence, now also saying the bucket name may not be right |
| A wrong region name (`eu-west-1`) | 400 `InvalidRegionName` | "The service answered with an error. Try again in a few minutes, and check the address." (from the code: a 400 with a code it did not know; the first run used `us-east-1`, which R2 accepts, so it did not show this) | No | "The region looks wrong for this bucket. Check the region the service shows for it." |
| Another valid-looking account id | No answer: the TLS handshake is refused (an alert, not a bad certificate) | "The service's security certificate could not be verified..." | No | "A secure connection to the service could not be made. Check that the address is spelled right, and that this computer's date and time are right." |
| `http://` for `https://` | Without "allow plain connections": nothing is sent, and the address is refused with "plain http is only allowed for this computer unless insecure connections are turned on" (right, a little technical). With them allowed: 301 to the same address with `https://` | "The address answered with a web page, or with something that is not an S3 service" (from the code and R2's real 301 page; the first run did not include this case) | No | "The service only takes secure connections. Use an address that begins with "https", not "http"." |

A region of `us-east-1` is not a mistake on R2 (it is an alias and R2 answers 200), so the report says "Reached the service". Each fix has a no-network test that plays R2's real reply with the account id and request ids left out (`bucketTestSetupMistakesAsCloudflareR2AnswersThem`).

## MinIO: the current edition

MinIO's community edition is archived: its repository says it is no longer maintained and is distributed as source only, and the images that were on Docker Hub and quay.io can no longer be pulled. The current edition (AIStor) runs from `quay.io/minio/aistor/minio` with a license file, and a free license exists for one computer. It was tested here on Nov 29, 2026: the bucket test passed 15 of 15 and conditional put is honored.

Two findings. The free license refuses the server's own encryption at rest, which does not matter to JeffDrive, because it encrypts before upload. And MinIO's documentation says a server with an expired license goes to a grace period, then read-only, then offline, so a JeffDrive user on MinIO whose uploads start failing should check the license first. MinIO lists an unfinished multipart upload only when the prefix is the upload's whole name, so a prefix listing such as `S3Store::listUnfinished("parts-")` finds none; the conformance run accepts that, JeffDrive never relies on a prefix listing, and the bucket test also asks by the whole name it used.

To run it: `tools/bucket-test.sh minio`. The script starts `jd-test-minio` on `127.0.0.1:29191` from the image pinned in the script (override with `JD_MINIO_IMAGE`) and reads the license from `$HOME/minio/minio.license` (override with `JD_MINIO_LICENSE`); the license is mounted read-only and never printed. If the image or the license file is missing, it prints one line saying which and exits 3 ("not run"). The container and its data are removed when the script ends.

## Garage: license and image

Garage is AGPL-3.0 (its repository's `LICENSE` file). The image is `dxflrs/garage` on Docker Hub, which is the one the Garage documentation names; the run used tag `v2.6.0`. The test container is named `jd-test-garage`, listens on `127.0.0.1:29190` only, keeps its data on a RAM disk (`--tmpfs`), is started with keys made fresh for the run (the server makes the access key, which the script reads and does not print), and is removed with its data when the script ends.

## When a service ignores or refuses the conditional put

`S3Store::putIfAbsent` sends `If-None-Match: *`. A service that does not implement it writes anyway, and the caller cannot tell from one call. `S3Store::probeConditionalPut()` finds out by writing a probe object twice and seeing whether the second write is refused (it removes the probe afterward). The app's "Test This Bucket" should run it once at setup and set `S3Options::trustConditionalPut = false` when the answer is no; `putIfAbsent` then looks first and writes after, which is what the journal did before this change, with the same small gap between the look and the write. The design's rule that a journal object is written only by its own computer is what makes that gap harmless in normal use; the condition is a second line of defense, not the first.

A service can also refuse the request: Backblaze B2 answers any write carrying `If-None-Match` with HTTP 501 `NotImplemented`, and a 400 `NotImplemented` or `InvalidArgument` that names the header counts the same (a 501 on a request without the header is still an outage and is retried). The store treats that as an answer, not an outage: no retries, it remembers for its lifetime that the service refuses the header (`S3Store::conditionalRefused()`), and `putIfAbsent` takes the look-first path above, with the same gap. The callers are the journal, which writes per-computer names, and the `protocol/2` marker, which every writer writes with the same bytes, so the gap is harmless for both; the key object and the packs use plain `put`. `probeConditionalPut()` now says honored, ignored, or refused.

A retried conditional put that finds the object already there reads the object back: if it holds exactly the bytes being written, the first try had gone through and only its answer was lost, so the call succeeds. Any other content is "another writer has this sequence", as before.

## Idle cost

The bar (design.md, "version 1 bar"): three computers, nothing changing, a simulated month, under 10 cents in requests. The test `ledger_three_computers_nothing_changing_for_a_simulated_month` (run with `tools/check.sh --slow`) runs three devices through 30 days on a counting store and prints what each asked for.

**How the month is run.** Each computer is in use 8 hours a day and off or asleep the other 16, when it asks nothing. Its program runs all month, so its one full read at the start is not in the count. It asks by the schedule in `engine/pollschedule.h`: every 30 seconds for the first 10 minutes after it wakes, then every minute until 15 minutes, every 2 minutes until 20, then every 5 minutes. Each ask is `Device::poll()`: one small request for the next batch of each of the other two computers, and one for the next number of the roster (`docs/format.md`, "The roster", which is how a computer that has just joined is noticed on this ask and not at the next search), each answered "not there". Once an hour (every 10 minutes in the first 10 minutes after waking) the ask also lists the journal folders with a delimiter, one LIST request, to hear of a computer it has never seen. No list of any journal or of the packs is made.

**What was counted** (all three computers, 30 days, from the test):

| Request class | Count | Per computer |
|---|---|---|
| LIST (journal folders, with a delimiter) | 719 | about 240 |
| GET (a ranged get of the next batch, or of the roster's next number, answered "not there") | 32,397 | about 10,800 |
| PUT, DELETE, bytes | 0 | 0 |

For comparison, before this change an idle pull listed 7 times (measured with 3 computers and 2,000 files). At the same 30-second pace for 8 hours a day with no back-off, that is 604,800 LISTs for the three computers in the month, about $3.02 at Amazon's list price below.

### Starting up and catching up

The test `startup_and_catch_up_requests_on_a_long_drive` (`tools/check.sh --slow`) builds a drive of three computers with 2,000 journal batches and 400 packs, and counts what one computer asks for in three cases. (a) The program restarts and nothing is new. (b) It pulls after another computer has published 50 changed files in 5 new packs. (c) A new computer joins the drive. "Before" is the engine as it was when a start listed `packs/` and read every pack's index, and read every batch of every computer again; "after" is now, when a batch names the packs it holds and a start folds the batches it has already read from its state folder.

| Case | | LIST | GET (range, tail, or whole) | Bytes read |
|---|---|---|---|---|
| a. Restart, nothing new | before | 2 | 2,804 | 222,911 |
| | after | 1 | 7 | 72 |
| b. Pull after 50 files in 5 new packs | before | 2 | 18 | 339,873 |
| | after | 1 | 9 | 337,677 |
| c. A new computer joins | before | 2 | 2,820 | 562,784 |
| | after | 2 | 2,013 | 551,060 |
| d. A new computer joins, with a checkpoint at batch 1,900 of 2,000 (journals only, no files) | before (c, no checkpoint, journals only) | 2 | 2,003 | about 228,000 |
| | after | 2 | 111 | 230,439 |

After a restart the one LIST is the journal folders (to hear of a new computer), three of the GETs are each computer's next batch, answered "not there", and four are the roster (its three entries, 24 bytes each, and the next number, answered "not there"; a start reads the roster to know whether it is in it). A pull never lists `packs/` now: it reads the two ranges (trailer and index) of each announced pack, 10 of the 18 requests in (b), and the rest fetch the 50 files, whose bytes are almost all of what is read. A new computer with no checkpoint to start from reads every batch once (2,000 GETs, the same as before) but only the 8 or so packs that the files in the folder need, not all 400, and makes no list of packs; its second LIST is the one of `checkpoint/`, which finds nothing on this drive.

**A checkpoint (row d)** is one object that holds every computer's batches up to a stated one (`docs/format.md`, "Checkpoints"). The test `a_joiner_on_a_drive_of_two_thousand_batches_with_a_checkpoint_at_nineteen_hundred` writes it at batch 1,900 and then adds 100 more batches. The joiner makes 2 LISTs (`checkpoint/` and the journal folders) and 111 GETs: 1 for the checkpoint, 1 for the last batch each of the 3 computers names (it must be in the journal and the same: that check is what refuses a checkpoint that is ahead of the journals), 100 for the batches after it, 3 for "nothing after this", one for each computer, and 4 for the roster. The 2,003 of the row above (2,000 batches and 3 misses; 2,007 with the roster) become 111, and the bytes stay about the same because the checkpoint carries the batches themselves (a drive's checkpoint is about as large as its journals; its gain is requests, not bytes). Then the joiner pulls its files, which costs the same with or without a checkpoint: the packs and ranges its files need. A computer that already has its journals in its state folder never reads a checkpoint, and one that finds none, or one that fails any check, reads every batch as in (c). A computer writes a checkpoint after a publish or pull once 500 batches have been read since the newest one it knows of and it has not written one in 24 hours: two LISTs of `checkpoint/` (one to see whether another computer wrote one first, one to find its own old ones), one PUT of the object, and a delete of each of its own older checkpoints beyond its newest two. Per month, with a checkpoint written at most once a day by each of three computers, that is about 90 PUTs and 180 LISTs at most, and only on a drive that grows by 500 batches in a day. A computer keeps the batches it has read in its state folder: for this drive 228 KB for all three computers' journals (at most 16 files for each), and 13 KB of pack index and list.

### Inputs: prices

Everything below is computed from this one table. A blank "not confirmed" means the price page could not be read or does not say; no number is taken from memory. Fetched November 28, 2026.

| Service | Price of a LIST | Price of a GET | Free allowance the page states | Source |
|---|---|---|---|---|
| Amazon S3 (Standard, US East N. Virginia) | $0.005 per 1,000 (the "PUT/COPY/POST or LIST" rate) | $0.0004 per 1,000 ("GET and all other requests") | None stated for requests (new accounts get credits; not counted here) | AWS's own price list file for S3, `pricing.us-east-1.amazonaws.com/offers/v1.0/aws/AmazonS3/current/us-east-1/index.json`, published 2026-11-27. The text of `aws.amazon.com/s3/pricing/` showed the GET rate but its tables did not load, so the file behind it was used |
| Cloudflare R2 (Standard) | $4.50 per million (Class A) | $0.36 per million (Class B; get and head) | Each month: 1 million Class A and 10 million Class B | `developers.cloudflare.com/r2/pricing/` |
| Backblaze B2 | Free (Class C) | Free (Class B) | Not needed | `backblaze.com/cloud-storage/transaction-pricing`: Classes A, B, and C each say "Cost: Free" |
| Wasabi | No charge | No charge | Not needed | `wasabi.com/cloud-storage-pricing`: "No charge for egress or API requests." It has a 90-day minimum on stored objects and a minimum charge tied to 1 TB, which are storage prices, not request prices |
| MinIO, Garage | Not applicable: a server you run has no per-request price | | | |

### Result

| Service | Month, three computers, requests only | Against the 10-cent bar |
|---|---|---|
| Amazon S3 | 719 LISTs = $0.0036, plus 32,397 GETs = $0.0130; **$0.017 (1.7 cents)** | Under, by a factor of 6 |
| Cloudflare R2 | $0.0032 + $0.0117 = **$0.015 (1.5 cents)** before the free allowance; **$0** with it, since 719 and 32,397 are far under 1 million and 10 million | Under, by a factor of 6 (or free) |
| Backblaze B2 | **$0** | Under |
| Wasabi | **$0** in requests | Under for requests (its storage minimum is a different matter) |
| MinIO, Garage | No request price | Not applicable |

This is the cost of idle polling only. It does not include the full read at each start of the program, a start that follows a change, the cost of the changes themselves, storage, or egress. A computer that is in use more than 8 hours a day, or whose program restarts every day, costs more in proportion (a restart is a few requests: see "Starting up and catching up"). A bucket whose key cannot list (Amazon answers 403, not 404, for a missing key then) adds one list per computer per search for new computers, as the reader checks that a 403 still means "not there".

## When a bucket says 403 for a missing key

A probe for a batch that is not there normally answers 404. Amazon answers 403 when the access key may not list the bucket. A reader that gets a 403 for the next batch asks once, with a list of that computer's journal folder, whether the batch is there. If it is not, the bucket's 403 means "not there", the reader remembers that for as long as the program runs, and later 403s cost nothing extra. If the list shows the batch is there, the 403 is a real refusal and is reported as such, never as "nothing new". When a bucket has been seen to answer this way, each search for new computers also checks every known computer's journal with one list, so a key whose rights changed later is noticed within the hour.

## Finding the packs of other computers

A journal batch names the pieces of a file by fingerprint, not by pack, so a computer that needs a piece it has no pack for has to find the pack. It does this by listing `packs/` and reading the trailer and the index (two requests) of each pack it has not read before; a pack's name is made from its bytes, so a known name is never read twice. That is one list per 1,000 packs plus two requests per new pack, made only when a pull needs a piece that no known pack holds. It is not made by a poll. A drive of 100 GB is about 6,000 packs of 16 MB: 6 list requests for a full look, and only the new packs are read.

Cheaper in requests, with a format change: put the pack's name beside each piece in the batch (or write each computer a small `packs-written` object next to its journal). Then no list of `packs/` is needed and a pull reads exactly the packs it needs. This is not built here.

## What the client does with a hostile or broken server

Everything the server sends is untrusted (a wrong endpoint, a captive portal, a broken proxy):

- Every response body is cut off at what was asked for: a range read keeps at most the range, a get takes `maxGetBytes` (512 MB unless set), a list reply at most 4 MB. The HTTP layer stops reading at the cap, so a server that sends gigabytes costs a few kilobytes of memory.
- List replies go through a small strict reader: no DOCTYPE, comments, CDATA, prefixed names, or entities beyond the five standard ones and numeric references; bounded depth, element count, name length, and text length. A key outside the requested prefix, out of order, repeated, over 1,024 bytes, or more entries than `max-keys` allowed is refused. A list that keeps promising more pages is stopped by a bound on pages, on repeated page tokens, and on empty pages.
- Redirects are never followed (a 3xx is reported as "check the endpoint and region"); the target is not repeated in the message.
- A page of HTML where an answer should be (a login page, a proxy error) is a short error that does not repeat the page.
- Messages carry fixed wording plus, at most, an error code from the server cut down to letters and digits. The access key, the secret, and the endpoint are never in a message, a URL, or a log.
- TLS: the certificate and the name are always checked for https; there is no switch. Plain http is refused unless the host is `127.0.0.1`, `::1`, or `localhost`, or `allowInsecure` is set. Proxy settings in the environment are ignored.

## For the Windows and macOS ports

`engine/http.h` is the only network interface and has nothing system-specific; `engine/http.cpp` is the libcurl implementation. `cmake/libcurl.cmake` already selects Schannel (the Windows certificate store) on Windows, so that port needs a build run and the unit tests that start a loopback server (`tests/http_test.cpp`, compiled out on Windows for now) ported to Winsock. macOS needs a decision: current curl has dropped Apple's old TLS backend, so either that port pins an OpenSSL (a second cmake file like the libsodium and libcurl ones), or it writes an `HttpClient` on the system's own URL loading and leaves libcurl out. `S3Store` and everything above it do not change either way.

## Transfer speed

A device sends and fetches packs with a small pool of workers (`Device::Options::transfers`, 1 to 16; 0, the default, is the rule in "Half the cores" below). Each worker makes one store request at a time. While four packs are on their way the cutter goes on with the next one, so a device holds at most the workers plus one pack in memory (about 20 MB each: a pack of 16 MB plus its last piece), and waits when every worker is busy. A journal batch is written only after every pack it depends on is in the bucket; a pack that fails fails the publish, and the packs that did arrive are written down, so the next publish does not send them again. A pull reads packs on the workers, and the workers also open, check, and write every piece of what they read (decrypt, hash, and write into the file's temporary name, each file under its own lock; a file of 4 MB or more is also made durable as it grows, every 64 MB and when whole). The calling thread only takes the finished fetches in, in order, for the index and the statuses, so a local file is still replaced only after every piece of it checked out, and only by the caller, after the group is durable. Fetches are handed to the pool ahead of need, so a slow request does not keep the others from being fetched and written; memory is at most `fetchConnections + 2` replies at a time (a reply is let go as soon as its pieces are written; on an encrypted drive one opened piece beside it), however many fetches wait. `restore_opens_and_writes_pieces_on_the_workers_and_holds_the_workers_worth_of_replies` checks the threads and the bound, and `two_workers_write_into_files_at_the_same_moment` that writes are not one at a time. Measured peak memory of a pull is about 130 MB plus 70 MB for each worker. `S3Store` no longer copies a request body (it sends the caller's bytes in place) or a reply (it moves it out), which took a publish's peak at four workers from 268 MB to 128 MB. `S3Store` and the HTTP client take requests from several threads (one libcurl handle per worker, kept open between requests, so a worker's connection is reused); `FolderStore` needed no change (every request works on its own temporary file and a rename).

Limits are a token bucket for the whole device, one for each direction (`TransferLimits`, `makeCurlClient(limits)`), taken in the transfer callbacks a few KB at a time, so four connections together keep to the number; the rate can be changed while transfers run. `requestPause()` stops a publish or pull at the next file or pack (never in the middle of a rename) and the next call goes on; a pull keeps the files it finished, a publish keeps the packs it sent. A proxy is an explicit option on `S3Options` (`proxyUrl`, `proxyUser`, `proxyPassword`); the environment's proxy variables are still ignored.

Measured on this computer against Garage on 127.0.0.1 (a local server, not an internet line), 2,004 files and 2,048 MB, incompressible, from a fixed seed (`tools/bucket-test.sh garage --speed --workers N`). The line is one plain 1 GB put and get through `S3Store`; that put also hashes the whole body and copies it in one thread, so it is itself well under what the server can take, and a percentage of it can pass 100. The machine was shared and busy (the load average beside each row is the one-minute number read at the end of the publish), so the numbers move by a third from run to run.

| | Publish MB/s | % of line put | Requests | Peak MB | CPU s | Load | Pull MB/s | % of line get | Peak MB | CPU s |
|---|---|---|---|---|---|---|---|---|---|---|
| before (one request at a time) | 45.5 | 54 | 127 | 85 | 29.8 | 6.5 | 95.0 | 45 | 101 | 12.1 |
| 1 worker | 56.5 | 73 | 127 | 108 | 32.2 | 21.9 | 65.4 | 25 | 125 | 13.5 |
| 4 workers | 145.5 | 203 | 127 | 268 | 36.6 | 34.8 | 90.2 | 52 | 385 | 15.0 |
| 8 workers | 154.9 | 203 | 127 | 471 | 35.1 | 22.0 | 92.5 | 37 | 627 | 13.7 |

After the change (three runs of `tools/bucket-test.sh garage --speed --workers N`, N = 1, 4, 8, the same data and seed as above). **The machine was far busier than for the rows above** (load 56 to 147 against 6 to 35), so MB/s and CPU seconds are not comparable with them; the share of the line, which is measured in the same run, is.

| After | Publish MB/s | % of line put | Peak MB | CPU s | Load | Pull MB/s | % of line get | Peak MB | CPU s | Load |
|---|---|---|---|---|---|---|---|---|---|---|
| 1 worker | 45.4 | 60 | 72 | 42.6 | 56.5 | 38.5 | 15 | 135 | 22.3 | 96.2 |
| 4 workers | 71.9 | 214 | 128 | 59.7 | 119.8 | 78.6 | 65 | 411 | 21.5 | 137.4 |
| 8 workers | 78.9 | 232 | 206 | 60.7 | 117.7 | 98.1 | 88 | 703 | 23.8 | 108.7 |

The line in those runs: put 76, 34, and 34 MB/s, get 250, 122, and 112 MB/s (the line slowed with the load too). Pull went from 52% and 37% of the line at 4 and 8 workers to 65% and 88%, and from 90 MB/s at both to 79 and 98 MB/s on a line that was half as fast; the pieces now open on every worker, so more workers help. A publish's peak memory fell by half at 4 workers (268 to 128 MB) and by more than half at 8 (471 to 206 MB). A pull's peak is a little higher (385 to 411 MB, 627 to 703 MB): a finished fetch now holds its opened pieces beside the reply until it is written. Pull CPU seconds were 21 to 24 against 14 to 15; much of that is the busy machine (CPU time grows when the cores are shared), and some may be the extra copies, so the CPU column is not settled. A run on an idle machine is still to be done.

The line itself in the earlier runs: put 72 to 85 MB/s, get 174 to 264 MB/s. Publish is bound by the cutter: cutting and fingerprinting alone, on one thread, run at 165 to 198 MB/s (12 s of CPU for the 2 GB, about a third of the publish's 35 s of CPU; the rest is the payload hash and body copy of each put, and libcurl). A speed limit was checked live: 2 MB/s each way over 20 seconds with four threads gave 2.01 MB/s up and 2.01 MB/s down. Not measured here: a real internet line, where the round trip of each request is long and more workers matter more.

### Requests, not bytes, on a hosted service

Fewer requests is still good (a pull went from 403 requests down to 128), and matters most on slow or distant services, where each request waits a round trip before any byte moves (Garage on this computer hides that). The gap between pull and the raw line on Cloudflare R2 turned out to be mostly the baseline, not the request count (see "What the real line showed", below). One run on Cloudflare R2, Nov 28 2026 (4 workers, 2 GB in 2,004 files of about 1 MB, one stream each way for the line): raw put 25.5 MB/s, raw get 41.9 MB/s, engine publish 46.6 MB/s in 127 requests, engine pull 29.7 MB/s in 402 requests, which is 71% of that raw get (a short raw sample: it understates the engine, for the reason in "What the real line showed"). The pull made three requests for each pack: the pack's trailer, then its index (both only to learn where the pieces are), then the pack itself. A device that is about to fetch a pack whole now makes one request: the bytes of the whole pack hold its index, and `restoreMany` reads the index from them and opens the wanted pieces from the same bytes (`parseWholePackIndex`; `Device::findPieces` leaves such packs unread when most of a version's batch is wanted). The rules, all in `engine/filestore.cpp`:

- A pack of which at least half its size is wanted comes whole (`kWholePackShare`). A pack whose index the device already has, from an announcement it read or its local cache, is never asked for its trailer or index again.
- Otherwise ranges are fetched, and ranges less than 256 KB apart are one request (`kRangeGap`).
- A pack wanted in two or more ranges, whose unwanted bytes are fewer than 8 MB for each range, comes whole instead (`kRangeWorth`): a request is worth about what a hosted service moves while it waits (a quarter of a second at 40 MB/s is 10 MB).
- Nothing about safety changed: a piece is written only after it is opened and matches its fingerprint, a local file is replaced only after every piece of it checked out, at most `fetchConnections + 2` replies are held at once, and a pack longer than `kMaxPackObjectBytes` is refused as before. A piece found in none of the packs read whole fails its file with NotFound, and the device then reads the other announced packs the usual way and tries that file once more.

`tools/bucket-test.sh garage --speed` can now show the gain on one computer: `--request-delay-ms N` makes every request through the test's store (the engine's and the line's alike) wait N ms before it starts, and the line is measured twice, as one stream and as the same number of requests in flight as the engine has workers (a parts upload and ranged gets), because a percentage of one stream is not a fair bar for four workers. Publish and pull are given as a percent of the parallel line. One run of each (Garage on 127.0.0.1, `--workers 4 --mb 2048 --raw-mb 1024 --request-delay-ms 250`, 2,004 files and 2,048 MB, 124 packs, a shared machine: the load average at the start of each run is in the table):

| | Publish MB/s | % of parallel line put | Publish requests | Pull MB/s | % of parallel line get | Pull requests | Pull peak MB | Load at start |
|---|---|---|---|---|---|---|---|---|
| before | 113.5 | 89 | 128 | 25.2 | 13 | 403 | 397 | 5.8 |
| after (final code) | 112.8 | 86 | 128 | 116.1 | 59 | 148 | 391 | 11.7 |

The line in the "before" and "after" runs: single stream put 88 and 82 MB/s, get 240 and 221 MB/s; four in flight put 127 and 120 MB/s, get 198 and 193 MB/s (in the final run 131 and 196 MB/s in flight). A run at load 116 with the same code gave 59.5 MB/s and 148 requests, so the request count is steady and the MB/s is not. The pull of the 403 requests was 124 trailers, 124 indexes, and about 150 requests for the packs themselves, and the rest the journal; now it is 2 journal reads, 2 lists, and 144 to 149 requests for the 124 packs, none of them a trailer. The 20 or so over one per pack were packs that two groups of files both needed: that pull restored 200 files at a time (`saveEvery`) and each group made its own plan. The pull now makes one plan for all of it (see "Where a pull's time went").

### Where a pull's time went

The speed tool (`tools/bucket-test.sh garage --speed`) now prints a breakdown that adds up to the pull's wall time, the seconds with 0 to `workers` pack reads in flight, the workers' own seconds writing and syncing, and the new connections opened (a connection is reused by every request after the first of each worker: 0 to 2 new ones in a whole pull, so reuse is not the loss).

One run on Cloudflare R2, Nov 28 2026 (4 workers, 2 GB in 2,004 files of about 1 MB), before this change: parallel raw get 56.2 MB/s (18.2 s for 1 GB); pull 38.6 MB/s, 69% of it (53.0 s, 148 requests for 124 packs, cpu 15.9 s, peak 383 MB). The 69% understates the engine: the raw sample was short (see "What the real line showed"). The request count explains about 1 s of the 17 s gap.

Correction (Nov 28 2026). An earlier version of this section said that moving the writing and the syncing of big files to the workers made a pull 4.2 times faster (133.4 s to 31.5 s). That was the machine, not the code: the first run was made while other programs were writing to the same disk, and the one `syncfs` for each group of 200 files waited for all of those writes (69 s of the 133 s). Measured one after the other under the same load, the code before and after that change gives the same time; an alternating A/B on Garage gave 115 to 117 MB/s both ways. The change does not make a pull faster by itself. What the change does is that a pull no longer waits on other programs' disk writes: each file is made durable with its own `fsync`, and the one call for a group now syncs only that group's small files. The table of those two runs is removed; they were not comparable.

The pull as it is now is one continuous stream. The fetch plan covers the whole pull; a pack is asked for once (a whole pack, or one stretch of ranges), in the order of the first file that wants it, so files finish steadily. The calling thread takes fetches in, keeps `2 x fetchConnections` fetches handed to the pool (the pool never runs dry while it makes a group durable, renames, and saves), and hands finished files over in groups of `saveEvery` (200): one call makes the group durable, each file is checked once more and renamed, and the snapshot is saved, with the fetches going on. The rules did not change: a piece is used only after it verifies, a local file is replaced only after every piece of it verified and its bytes are synced, the snapshot never names a file that is not in place, and a stop at any moment loses nothing and does not fetch again a file already in place (the stop hooks of the tests and the simulation are where they were: after the group is restored, after it is durable, before each rename, in each rename, and before the snapshot).

Connections and threads are counted apart. `Device::Options::fetchConnections` (default `transfers`, at most 16) is how many requests are in flight: a thread that waits for the network costs no processor time, so it may be set higher than the cores where a line gains from it. The reply goes to one of the `transfers` busy threads (the budget of "Half the cores"), which opens, checks, and writes it, and the fetch thread asks again at once. Memory is at most `fetchConnections + 2` replies (a fetch takes one of that many slots before it asks and gives it back when its reply is written) and at most `kMaxOpenFiles` (64) files open and unfinished: when the limit is near, the plan picks the pack that completes the open files, and a piece that would open one more is held back and its file is made in a second pass. Speed limits and pause apply to every fetch (a pause stops the next fetch, and what was finished but not yet handed over is fetched again by the next call).

One run each, Garage on 127.0.0.1, `--workers 4 --mb 2048 --raw-mb 1024 --request-delay-ms 250`, 2,004 files and 2,048 MB, 124 packs, in this order on a computer with load 6 to 13: main (commit 0672d34), 8, 4, and 6 fetch connections, main again, and 8 again. The raw lines are measured with the same number of requests in flight as the pull has fetch connections; the "% of raw get x4" column is the bar the earlier tables used.

| Pull, 4 workers, 250 ms delay | Seconds | MB/s | % of raw get x4 (196 MB/s) | % of raw get at its own connections | Pack requests | MB downloaded | Peak MB | Load at start | Seconds with n pack reads in flight |
|---|---|---|---|---|---|---|---|---|---|
| main, 4 | 17.5 | 117.3 | 60 | 60 | 144 | 2,233 | 395 | 7.0 | 0: 2.7, 1: 2.3, 2: 1.8, 3: 1.7, 4: 9.0 |
| main again, 4 | 17.2 | 118.8 | 60 | 60 | 144 | 2,233 | 373 | 6.4 | 0: 2.6, 1: 2.4, 2: 1.7, 3: 1.8, 4: 8.8 |
| stream, 4 connections | 13.8 | 147.9 | 75 | 75 | 124 | 2,048 | 385 | 8.7 | 0: 3.2, 1: 0.3, 2: 0.4, 3: 0.3, 4: 9.7 |
| stream, 6 connections | 8.4 | 244.3 | 125 | 88 (277 MB/s) | 124 | 2,048 | 497 | 6.3 | 0: 1.3, 1: 0.0, 2: 0.1, 3: 0.0, 4: 0.4, 5: 0.4, 6: 6.1 |
| stream, 8 connections | 6.6 | 309.7 | 158 | 84 (370 MB/s) | 124 | 2,048 | 547 | 7.9 | 0: 1.3, 1: 0.0, 2: 0.1, 3: 0.0, 4: 0.1, 5: 0.0, 6: 0.4, 7: 0.4, 8: 4.3 |
| stream, 8 connections again | 6.7 | 307.0 | 158 | 84 (367 MB/s) | 124 | 2,048 | 567 | 13.1 | 0: 1.3, 1: 0.0, 2: 0.1, 3: 0.0, 4: 0.1, 5: 0.0, 6: 0.3, 7: 0.5, 8: 4.2 |

The two runs of main and the two of 8 connections agree within 3%; the other settings had one run. Each pack is asked for once (124 requests, 2,048 MB for 2,048 MB). The 1.3 s with nothing in flight is the setup before the first fetch (the journal and the lists, 1.2 s), not a pause between groups. At the same number of connections the pull reaches 75, 88, and 84% of the raw get (4, 6, and 8): the rest is the first round of fetches, which cannot overlap the setup, and the writing and opening of the last packs. The 90% bar is not yet reached at 8 connections on this computer; 6 connections, which fits the work in the pack count best, reached 88%. In the 8-connection runs at most 10 replies (8 and 2) were held, at most 4 threads were opening and writing at once while 8 requests were in flight, and at most 4 files were open and unfinished. Peak memory (the process, from `/proc`) is higher with more connections: 385, 497, and 547 MB for 4, 6, and 8.

Each request waits for a round trip before any byte moves, so with a delay added to every request a pull of many packs is limited by how many requests are in flight: 124 packs at 4 in flight are 31 rounds of waiting, and at 8 they are 16. That is why the connections are counted apart from the cores. The local gain of 2.6 times at 8 connections is not what a hosted service gives; see the real-service series below.

| Pull, before the stream (main), one run on Cloudflare R2, Nov 28 2026 | Seconds | MB/s | % of raw get | Raw get x4 MB/s | Requests | Peak MB | CPU s |
|---|---|---|---|---|---|---|---|
| 4 workers | 53.0 | 38.6 | 69 | 56.2 | 148 | 383 | 15.9 |

| Cloudflare R2, Nov 28 2026, three alternating rounds, 2 GB in 2,004 files, 4 workers, a busy machine | MB/s, in order of the rounds |
|---|---|
| Raw get x4 | 77.3, 83.2, 84.5, 74.1, 87.1, 68.8 |
| Raw get x8 | 36.7, 43.7, 47.9 |
| Pull with 4 fetch connections | 54.6, 56.5, 47.9 |
| Pull with 8 fetch connections | 46.6, 47.4, 47.8 |
| Publish | 66.1, 51.0, 46.1, 61.1, 55.0, 53.2 |
| Raw put x4 | 12.8 (an outlier), 67.4, 53.1, 60.0, 71.7, 59.0 |

On the real service 8 connections did not beat 4 (and cost about 200 MB more memory), and the raw get was slower at 8 than at 4. The pretend-delay test overstated the gain because the local server has no shared line: every request waits alone, so more requests in flight always help there. Every pull made 128 requests (124 for packs, 2 for the journal, and 2 lists). The raw-get percentages in this table and in the ones above come from a short raw sample and understate the engine; the gap they show was mostly the baseline (see below). The default is therefore the worker count, and `fetchConnections` remains for lines where more helps.

### What the real line showed

Measured Nov 28 to 30, 2026, on one home line, one run or a few runs for each cell, with 2 GB in 2,004 files, 16 MB packs, and 4 workers. Nothing here says why a number is what it is.

| Service | Publish, % of the plain line over 4 connections | Pull with the automatic connection count | Connections the pull settled at | Pull, other settings |
|---|---|---|---|---|
| Cloudflare R2 | 93 to 103 | 43 to 71 MB/s | stayed at 4 or 6 | |
| Amazon S3 | 96 to 110 (78 to 82 before the upload-queue fix) | 28 to 35 MB/s | 8 to 10 | 12 to 18 MB/s fixed at 4 |
| Wasabi | 115 | 17.5 to 20.6 MB/s | 6 | about 10 MB/s for the plain line at 4 |
| Backblaze B2 | 93 | 51 to 53 MB/s | stayed at 4 to 6 | |

The peak memory of the pull was 400 to 460 MB in the test tool. A short transfer bursts (on R2 the plain get gave 61 and 98 MB/s for 256 MB and about 50 MB/s for 2 GB), so the tool compares only transfers of the same size: `--speed` moves the same number of bytes as the tree, in objects of the pack size, right before the publish and right before the pull, and prints the percentages against that. Its single-stream sample (`--raw-mb`) is shown but is used for no percentage. Packs of 16, 32, and 64 MB gave the same pull speed on R2, so packs stay 16 MB.

On each service one request in a few hundred was seen to crawl: on R2 one request ran at 0.1 MB/s for 239 s, and on S3 one upload ran at about an eighth of the normal speed. The engine now asks again for such a request.

### Half the cores

The rule is "syncing never uses more than half the processor cores unless asked". `Device::Options::transfers` of 0 (the default) means `min(4, max(1, cores / 2))` workers (`defaultTransfers(cores)`; 1 core, 2, and 3 give one worker, 4 give two, 8 or more give four), and `Options::cores` (0 asks the computer) is there so a test can pretend. How it is counted: the budget is `max(1, cores / 2)` busy threads. While files are cut, the thread that cuts, fingerprints, and seals the pieces is one of them, so a publish keeps at most `budget - 1` packs on their way (`cuttingWindow`): with 8 cores, four workers exist but three packs are in flight with the cutter; with 4 cores, one; with 2 or fewer, none, and the cutting thread sends each pack itself. A pull has no cutter (its calling thread mostly waits for the workers and writes what they open), so it uses all `defaultTransfers` workers. A number given in `transfers`, or a pool the caller supplies (the simulation's pretend pool), is taken as it is: that is the "unless asked". The simulation still replays exactly. Not counted: the threads libcurl and the operating system run for the network, and the cores the checks of a stopped publish use.

## What the Garage run found about parts and links

`tools/bucket-test.sh garage` runs `testBucket` and a 40 MiB upload in parts that is stopped after three parts and carried on by a new store from the saved record (the three finished parts are kept, five are sent, and the object matches byte for byte). On Garage 2.6.0:

- Uploads in parts: supported, and `testBucket`'s 10 MiB object (two parts) takes about 0.3 s. Garage lists a part's tag before its number, so the list of parts is read with its fields in any order.
- Time-limited links: supported. A link fetched with plain curl and no signing headers gives the object's bytes; a link whose signature was changed answers 403; a link made for 2 seconds answers 200 at once and **400** (not 403) after 4 seconds.
- Conditional put: not honored (as above), so `testBucket` reports it. Nothing stops working, because each computer writes only its own records.
- A missing key answers 404.
- The whole `testBucket` takes about 0.4 s on this computer (loopback), and removes everything it wrote.

## Test This Bucket

`testBucket` (`engine/buckettest.*`) checks what a service can do in under a minute and says, in plain words, what will not work. The report is data: for each check an id, passed, failed, skipped, or too slow, the time taken, and a sentence for the user. It writes under one `jeffdrive-test-<UTC yyyymmddThhmmssZ>-<16 hex random>/` name and removes all of it at the end (even after a failure in the middle). It also removes what an earlier run that was stopped half way left (files and unfinished uploads), but only under a name that matches that pattern exactly and whose time is more than 24 hours older than the service's clock (its Date header, or this computer's clock if there is none). Another run's fresh files, and any object with a different name such as `jeffdrive-test-notes.txt`, are never touched. The cleanup looks at 1,000 keys at most per run, and its sentence says when more remain. It holds no key, secret, or signed link.

| Check | Required | If it fails |
|---|---|---|
| connect (the bucket can be listed) | yes | the setup mistake gets its own sentence: wrong access key, wrong secret, no such bucket, no permission to list, wrong region (the region the service names, if it names one), an address that is not an S3 service (a web page came back), a certificate problem, an address that cannot be reached, a clock too far off |
| store, fetch, part of an object, list by name, delete, the end of an object (suffix range; every pack's trailer is read this way) | yes | the bucket cannot be used |
| uploads in parts (a 10 MiB object, two parts) | no | "large shared files will not upload" |
| time-limited link (made, then fetched with no signing headers) | no | "Share Link will not be available" |
| read-after-write | no | changes may reach another computer late |
| list-after-write, ten rounds (store a file, list at once, every file stored so far must be listed) | no | changes may reach another computer late, and cleanup is unavailable for this bucket |
| conditional put (honored, ignored, or refused) | no | reported as which of the three; an ignored or refused answer is a `[note]`, not a failure, and the summary stays "This bucket works with JeffDrive." |
| saving a computer's record of changes (the same stored-only-if-absent write sync uses, then read back) | yes | the bucket cannot be used, and "This bucket works with JeffDrive" is never printed |
| clock difference (from the Date header) | no | said in minutes, ahead or behind; signing fails past about 15 |
| a missing key answers 404 or 403 | no | reported, not a failure (403 is what an unlisted key gets from Amazon) |
| LastModified (every listed file has one, UTC, within an hour of the service's Date) | no | cleanup is unavailable for this bucket; with no Date to compare against, the check is "skipped" and cleanup is just as unavailable |
| CopyObject (a file copied inside the bucket, the source left in place) | no | cleanup is unavailable for this bucket |
| versioning (GetBucketVersioning; asked, never changed) | no | on, or paused with versions kept: a `[note]` ("This bucket keeps every deleted file (versioning is on). JeffDrive's cleanup will not free space here."); cleanup still runs. The call missing or refused: "Could not check", skipped. Object lock needs versioning, so this one question covers both |
| lifecycle rule (GetBucketLifecycleConfiguration; asked, never changed) | no | an enabled rule that expires files by age: a `[note]` ("This bucket deletes files by age by itself. JeffDrive cannot protect them from that rule."). No configuration (`NoSuchLifecycleConfiguration`) is "none". Any other answer: "Could not check", skipped. A rule that only aborts unfinished uploads is not a warning |

`BucketReport::cleanupAvailable` is true only when the bucket is usable and LastModified, list-after-write, and CopyObject all passed (a skip or "too slow" leaves it false); `keepsDeletedFiles` and `deletesByAge` say what the two warnings saw. Nothing reads these yet. `ObjectStore::listTimed` is the listing with each key's LastModified (whole seconds, UTC, the fraction cut off; `kNoTime` when the service left it out or wrote it in a form that is not `...Z`); `list` is unchanged. The drive's retention policy is ordered by that LastModified, and `ServiceClockGuard` (`engine/servicetime.h`) is the check the cleanup will make of the service's clock before it moves anything.

A check that times out is "too slow", never "failed". Each call waits at most 8 seconds to connect and 12 for a stalled transfer, tries twice, and the whole test stops starting new checks after 60 seconds.

### Uploads in parts

A service takes a large object as numbered parts of 5 MiB or more (only the last may be smaller), at most 10,000 of them, then joins them. `S3Store::startUpload`, `uploadPart`, `completeUpload`, `abortUpload`, `listParts`, and `listUnfinished` are the calls; `uploadInParts` (`engine/partupload.*`) drives them from a source that is read one part at a time, so one part is in memory. The part size is the smallest whole number of MiB, at least 5, that fits the object in 10,000 parts (5 TiB is the most). A resume record (upload id, part size, each finished part's number, size, and tag) can be saved after every part and carried into a later run. It is never believed on its own: the service is asked which parts it holds, and only the parts that match the record are kept; a record for another file, with a part number out of range, or for an upload the service no longer has starts over. Every reply is bounded like the rest of the store: part numbers in range and increasing, tags at most 256 characters, a bounded number of pages and entries.

### Time-limited links

`S3Store::presignGet(key, seconds)` signs a GET into the query string (1 second to 7 days; anything else is refused). The test for it is Amazon's published `examplebucket` example, byte for byte. The link has the access key id and a signature and never the secret.

## How to test a service

Cloudflare R2 has been run (Nov 28 2026, above); Amazon S3, Backblaze B2, and Wasabi were run on Nov 29 2026 (bucket tests in the table below; the full engine test passed on Wasabi; on Backblaze B2 it stopped on the refused header, fixed in the engine, hosted rerun pending, see the table above). Each needs a small bucket made for the test and a key that may list, read, write, and delete in it.

The whole thing in one command: put the values in a private file (`JD_ACCESS_KEY_ID`, `JD_SECRET_ACCESS_KEY`, `JD_ENDPOINT`, `JD_BUCKET`, and optionally `JD_REGION`, default `auto`, and `JD_PATH_STYLE=0` for bucket-name addressing) and run `tools/bucket-test.sh hosted <file>`. It builds the program, runs the whole conformance and then `--test` under a fresh `jeffdrive-test-<UTC time>-<16 hex>/` prefix, removes that prefix (and any unfinished part upload) even when something failed, masks a 32-digit account id in everything it prints, and exits 0 only if every check passed. It writes under 300 MB, and never runs `--speed`: that moves 2 GB and needs the owner's say-so against a hosted service. `drivebucket --mistakes` makes the six set-up mistakes from the right values and prints the sentence each gets, and `drivebucket --count` lists what a bucket holds. By hand: build the program once with `tools/bucket-test.sh garage` (it leaves `build/bucket-bin/drivebucket`), then set the keys in the environment, never on the command line:

```
export JD_ACCESS_KEY_ID=...        # the test key's id
export JD_SECRET_ACCESS_KEY=...    # its secret
build/bucket-bin/drivebucket --test <endpoint> <region> <bucket> [--virtual-host]
```

It prints the report as plain lines and exits 0 only if the bucket is usable. `--virtual-host` addresses the bucket as the first part of the host name (`bucket.host/key`); without it the bucket is in the path (`host/bucket/key`).

| Service | Command | Addressing | Not yet run |
|---|---|---|---|
| Amazon S3 | `drivebucket --test https://s3.us-east-1.amazonaws.com us-east-1 <bucket> --virtual-host` (the region in the endpoint and the second argument are the bucket's own) | bucket-name | run Nov 29 2026, 15 of 15 |
| Cloudflare R2 | `drivebucket --test https://<account-id>.r2.cloudflarestorage.com auto <bucket>` | path | run Nov 28 2026, all pass |
| Backblaze B2 | `drivebucket --test https://s3.us-west-001.backblazeb2.com us-west-001 <bucket>` (the region in the endpoint and the second argument are the one on the bucket's page) | path | run Nov 29 2026 (`us-west-001`), 14 of 15 |
| Wasabi | `drivebucket --test https://s3.us-east-1.wasabisys.com us-east-1 <bucket>` (the region the bucket was made in; `s3.wasabisys.com` is `us-east-1`) | path | run Nov 29 2026, 15 of 15 |

What the run must settle for each of the three that are left (R2 is settled above; its set-up replies were `Unauthorized` for a wrong key id, `InvalidRegionName`, and a refused handshake for an account that does not exist): whether parts, links, and conditional puts are honored; whether a missing key answers 404 or 403; the clock difference; and the exact wording of each service's refusal for a wrong key, secret, region, and bucket, since the setup sentences are chosen from the error codes of Amazon's own documentation and the other three may word them differently.

## What comes next (not in this slice)

Wiring these into the device and the app (Test This Bucket in the settings, shared copies and their links), the request budget, bucket versioning settings, and the four hosted services' accounts.
