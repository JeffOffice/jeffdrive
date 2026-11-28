# Storage services

What JeffDrive's S3 client (`engine/s3store.*`) has been run against, how each of the six services is addressed, and what was found. "Tested here" means `tools/bucket-test.sh` ran the whole conformance program (`tests/drivebucket.cpp`) against a real server on a development computer. The four hosted services need an account and a small test bucket; they are marked "needs an account" and have not been run. Anything in the table that comes from a service's own documentation, not from a run, says so.

| Service | Tested here | Addressing | Region rule | Conditional put (`If-None-Match: *`) | Oddities |
|---|---|---|---|---|---|
| Amazon S3 | Needs an account | Bucket-name (`bucket.s3.<region>.amazonaws.com`) is the current form; path-style still works for existing buckets | The bucket's own region, signed into every request; a wrong one gets a redirect, which JeffDrive refuses to follow and reports | Documented as supported; to be tested | A request for a missing key answers 403, not 404, when the key has no permission to list the bucket; a bucket name with dots fails the certificate check in bucket-name form, so those use path-style |
| Cloudflare R2 | Needs an account | Both: `<account>.r2.cloudflarestorage.com` with the bucket in the path, or the bucket as the first label | `auto` (documented; the other names are accepted as aliases) | To be tested | The endpoint holds the account id, so it is part of the setup preset |
| Backblaze B2 | Needs an account | Both | Taken from the endpoint (`s3.<region>.backblazeb2.com`, for example `us-west-004`) | To be tested | Application keys are limited to one bucket or all of them; the preset must say which |
| Wasabi | Needs an account | Both | The bucket's region, in the endpoint (`s3.<region>.wasabisys.com`) | To be tested | Charges a 90-day minimum for every object, so "history kept N days" has a price floor there |
| MinIO | **Not run** (see below) | Path-style; bucket-name form only if the server is told its domain | `us-east-1` unless the server is set otherwise | Documented as supported; not run | The community edition no longer ships images or binaries |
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

## MinIO: why it was not run

MinIO's community edition is archived. Its repository says it is no longer maintained and is distributed as source only: no prebuilt binaries, and the images that were on Docker Hub (`minio/minio`) and quay.io (`quay.io/minio/minio`) can no longer be pulled (both answered "does not exist" or "unauthorized" on the day of the work, November 28, 2026). The last release was `RELEASE.2025-10-15T17-29-55Z`. The license is AGPL-3.0. The vendor's replacement, AIStor Free, is a download under a separate free license that someone has to accept; that was not done here. Building the old source with Go into a local image is the route the repository itself describes, but it adds a toolchain and an unmaintained server, so it was left for a decision.

`tools/bucket-test.sh minio` is written (it takes an image from `JD_MINIO_IMAGE`, makes the bucket with a signed `curl` request, and runs the same program), but it has never run, so treat it as unproven. Whether MinIO should remain in the "six tested services" is a question for the design: the list in `design.md` was made before this was known.

## Garage: license and image

Garage is AGPL-3.0 (its repository's `LICENSE` file). The image is `dxflrs/garage` on Docker Hub, which is the one the Garage documentation names; the run used tag `v2.6.0`. The test container is named `jd-test-garage`, listens on `127.0.0.1:29190` only, keeps its data on a RAM disk (`--tmpfs`), is started with keys made fresh for the run (the server makes the access key, which the script reads and does not print), and is removed with its data when the script ends.

## When a service ignores the conditional put

`S3Store::putIfAbsent` sends `If-None-Match: *`. A service that does not implement it writes anyway, and the caller cannot tell from one call. `S3Store::probeConditionalPut()` finds out by writing a probe object twice and seeing whether the second write is refused (it removes the probe afterward). The app's "Test This Bucket" should run it once at setup and set `S3Options::trustConditionalPut = false` when the answer is no; `putIfAbsent` then looks first and writes after, which is what the journal did before this change, with the same small gap between the look and the write. The design's rule that a journal object is written only by its own computer is what makes that gap harmless in normal use; the condition is a second line of defense, not the first.

A retried conditional put that finds the object already there reads the object back: if it holds exactly the bytes being written, the first try had gone through and only its answer was lost, so the call succeeds. Any other content is "another writer has this sequence", as before.

## Idle cost

The bar (design.md, "version 1 bar"): three computers, nothing changing, a simulated month, under 10 cents in requests. The test `ledger_three_computers_nothing_changing_for_a_simulated_month` (run with `tools/check.sh --slow`) runs three devices through 30 days on a counting store and prints what each asked for.

**How the month is run.** Each computer is in use 8 hours a day and off or asleep the other 16, when it asks nothing. Its program runs all month, so its one full read at the start is not in the count. It asks by the schedule in `engine/pollschedule.h`: every 30 seconds for the first 10 minutes after it wakes, then every minute until 15 minutes, every 2 minutes until 20, then every 5 minutes. Each ask is `Device::poll()`: one small request for the next batch of each of the other two computers, which the bucket answers "not there". Once an hour (every 10 minutes in the first 10 minutes after waking) the ask also lists the journal folders with a delimiter, one LIST request, to hear of a computer it has never seen. No list of any journal or of the packs is made.

**What was counted** (all three computers, 30 days, from the test):

| Request class | Count | Per computer |
|---|---|---|
| LIST (journal folders, with a delimiter) | 719 | about 240 |
| GET (a ranged get of the next batch, answered "not there") | 21,598 | about 7,200 |
| PUT, DELETE, bytes | 0 | 0 |

For comparison, before this change an idle pull listed 7 times (measured with 3 computers and 2,000 files). At the same 30-second pace for 8 hours a day with no back-off, that is 604,800 LISTs for the three computers in the month, about $3.02 at Amazon's list price below.

### Starting up and catching up

The test `startup_and_catch_up_requests_on_a_long_drive` (`tools/check.sh --slow`) builds a drive of three computers with 2,000 journal batches and 400 packs, and counts what one computer asks for in three cases. (a) The program restarts and nothing is new. (b) It pulls after another computer has published 50 changed files in 5 new packs. (c) A new computer joins the drive. "Before" is the engine as it was when a start listed `packs/` and read every pack's index, and read every batch of every computer again; "after" is now, when a batch names the packs it holds and a start folds the batches it has already read from its state folder.

| Case | | LIST | GET (range, tail, or whole) | Bytes read |
|---|---|---|---|---|
| a. Restart, nothing new | before | 2 | 2,804 | 222,911 |
| | after | 1 | 3 | 0 |
| b. Pull after 50 files in 5 new packs | before | 2 | 18 | 339,873 |
| | after | 1 | 18 | 340,037 |
| c. A new computer joins | before | 2 | 2,820 | 562,784 |
| | after | 1 | 2,019 | 553,348 |

After a restart the one LIST is the journal folders (to hear of a new computer) and the three GETs are each computer's next batch, answered "not there". A pull never lists `packs/` now: it reads the two ranges (trailer and index) of each announced pack, 10 of the 18 requests in (b), and the rest fetch the 50 files, whose bytes are almost all of what is read. A new computer reads every batch once (2,000 GETs, the same as before) but only the 8 or so packs that the files in the folder need, not all 400, and makes no list of packs. A computer keeps the batches it has read in its state folder: for this drive 228 KB for all three computers' journals (at most 16 files for each), and 13 KB of pack index and list.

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
| Amazon S3 | 719 LISTs = $0.0036, plus 21,598 GETs = $0.0086; **$0.012 (1.2 cents)** | Under, by a factor of 8 |
| Cloudflare R2 | $0.0032 + $0.0078 = **$0.011 (1.1 cents)** before the free allowance; **$0** with it, since 719 and 21,598 are far under 1 million and 10 million | Under, by a factor of 9 (or free) |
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

A device sends and fetches packs with a small pool of workers (`Device::Options::transfers`, 1 to 16, default 4). Each worker makes one store request at a time. While four packs are on their way the cutter goes on with the next one, so a device holds at most the workers plus one pack in memory (about 20 MB each: a pack of 16 MB plus its last piece), and waits when every worker is busy. A journal batch is written only after every pack it depends on is in the bucket; a pack that fails fails the publish, and the packs that did arrive are written down, so the next publish does not send them again. A pull reads packs on the workers and checks and writes the pieces on its own thread, in the same order as before. `S3Store` and the HTTP client take requests from several threads (one libcurl handle per worker, kept open between requests, so a worker's connection is reused); `FolderStore` needed no change (every request works on its own temporary file and a rename).

Limits are a token bucket for the whole device, one for each direction (`TransferLimits`, `makeCurlClient(limits)`), taken in the transfer callbacks a few KB at a time, so four connections together keep to the number; the rate can be changed while transfers run. `requestPause()` stops a publish or pull at the next file or pack (never in the middle of a rename) and the next call goes on; a pull keeps the files it finished, a publish keeps the packs it sent. A proxy is an explicit option on `S3Options` (`proxyUrl`, `proxyUser`, `proxyPassword`); the environment's proxy variables are still ignored.

Measured on this computer against Garage on 127.0.0.1 (a local server, not an internet line), 2,004 files and 2,048 MB, incompressible, from a fixed seed (`tools/bucket-test.sh garage --speed --workers N`). The line is one plain 1 GB put and get through `S3Store`; that put also hashes the whole body and copies it in one thread, so it is itself well under what the server can take, and a percentage of it can pass 100. The machine was shared and busy (the load average beside each row is the one-minute number read at the end of the publish), so the numbers move by a third from run to run.

| | Publish MB/s | % of line put | Requests | Peak MB | CPU s | Load | Pull MB/s | % of line get | Peak MB | CPU s |
|---|---|---|---|---|---|---|---|---|---|---|
| before (one request at a time) | 45.5 | 54 | 127 | 85 | 29.8 | 6.5 | 95.0 | 45 | 101 | 12.1 |
| 1 worker | 56.5 | 73 | 127 | 108 | 32.2 | 21.9 | 65.4 | 25 | 125 | 13.5 |
| 4 workers | 145.5 | 203 | 127 | 268 | 36.6 | 34.8 | 90.2 | 52 | 385 | 15.0 |
| 8 workers | 154.9 | 203 | 127 | 471 | 35.1 | 22.0 | 92.5 | 37 | 627 | 13.7 |

The line itself in those runs: put 72 to 85 MB/s, get 174 to 264 MB/s. Publish is now bound by the cutter: cutting and fingerprinting alone, on one thread, run at 165 to 198 MB/s (12 s of CPU for the 2 GB, about a third of the publish's 35 s of CPU; the rest is the payload hash and body copy of each put, and libcurl), so a publish at 150 MB/s is within about 15% of it. Pull gains little from more workers: one thread checks every piece's fingerprint and writes it, and that is what it waits on. A speed limit was checked live: 2 MB/s each way over 20 seconds with four threads gave 2.01 MB/s up and 2.01 MB/s down. Not measured here: a real internet line, where the round trip of each request is long and more workers matter more, and a machine with few cores (the pool is four threads whatever the core count: the rule "never more than half the cores" is not enforced yet).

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
| read-after-write, list-after-write | no | changes may reach another computer late |
| conditional put | no | "Nothing stops working": each computer writes only its own records |
| clock difference (from the Date header) | no | said in minutes, ahead or behind; signing fails past about 15 |
| a missing key answers 404 or 403 | no | reported, not a failure (403 is what an unlisted key gets from Amazon) |

A check that times out is "too slow", never "failed". Each call waits at most 8 seconds to connect and 12 for a stalled transfer, tries twice, and the whole test stops starting new checks after 60 seconds.

### Uploads in parts

A service takes a large object as numbered parts of 5 MiB or more (only the last may be smaller), at most 10,000 of them, then joins them. `S3Store::startUpload`, `uploadPart`, `completeUpload`, `abortUpload`, `listParts`, and `listUnfinished` are the calls; `uploadInParts` (`engine/partupload.*`) drives them from a source that is read one part at a time, so one part is in memory. The part size is the smallest whole number of MiB, at least 5, that fits the object in 10,000 parts (5 TiB is the most). A resume record (upload id, part size, each finished part's number, size, and tag) can be saved after every part and carried into a later run. It is never believed on its own: the service is asked which parts it holds, and only the parts that match the record are kept; a record for another file, with a part number out of range, or for an upload the service no longer has starts over. Every reply is bounded like the rest of the store: part numbers in range and increasing, tags at most 256 characters, a bounded number of pages and entries.

### Time-limited links

`S3Store::presignGet(key, seconds)` signs a GET into the query string (1 second to 7 days; anything else is refused). The test for it is Amazon's published `examplebucket` example, byte for byte. The link has the access key id and a signature and never the secret.

## How to test a service

None of these has been run: **not yet run**, all four. Each needs a small bucket made for the test and a key that may list, read, write, and delete in it. Build the program once with `tools/bucket-test.sh garage` (it leaves `build/bucket-bin/drivebucket`), then set the keys in the environment, never on the command line:

```
export JD_ACCESS_KEY_ID=...        # the test key's id
export JD_SECRET_ACCESS_KEY=...    # its secret
build/bucket-bin/drivebucket --test <endpoint> <region> <bucket> [--virtual-host]
```

It prints the report as plain lines and exits 0 only if the bucket is usable. `--virtual-host` addresses the bucket as the first part of the host name (`bucket.host/key`); without it the bucket is in the path (`host/bucket/key`).

| Service | Command | Addressing | Not yet run |
|---|---|---|---|
| Amazon S3 | `drivebucket --test https://s3.us-east-1.amazonaws.com us-east-1 <bucket> --virtual-host` (the region in the endpoint and the second argument are the bucket's own) | bucket-name | not yet run |
| Cloudflare R2 | `drivebucket --test https://<account-id>.r2.cloudflarestorage.com auto <bucket>` | path | not yet run |
| Backblaze B2 | `drivebucket --test https://s3.us-west-004.backblazeb2.com us-west-004 <bucket>` (the region in the endpoint and the second argument are the one on the bucket's page) | path | not yet run |
| Wasabi | `drivebucket --test https://s3.us-east-1.wasabisys.com us-east-1 <bucket>` (the region the bucket was made in; `s3.wasabisys.com` is `us-east-1`) | path | not yet run |

What the run must settle for each service: whether parts, links, and conditional puts are honored; whether a missing key answers 404 or 403; the clock difference; and the exact wording of each service's refusal for a wrong key, secret, region, and bucket, since the setup sentences are chosen from the error codes of Amazon's own documentation and the other three may word them differently.

## What comes next (not in this slice)

Wiring these into the device and the app (Test This Bucket in the settings, shared copies and their links), the request budget, bucket versioning settings, and the four hosted services' accounts.
