# Storage services

What JeffDrive's S3 client (`engine/s3store.*`) has been run against, how each of the six services is addressed, and what was found. "Tested here" means `tools/bucket-test.sh` ran the whole conformance program (`tests/drivebucket.cpp`) against a real server on a development computer. The four hosted services need an account and a small test bucket; they are marked "needs an account" and have not been run. Anything in the table that comes from a service's own documentation, not from a run, says so.

| Service | Tested here | Addressing | Region rule | Conditional put (`If-None-Match: *`) | Oddities |
|---|---|---|---|---|---|
| Amazon S3 | Needs an account | Bucket-name (`bucket.s3.<region>.amazonaws.com`) is the current form; path-style still works for existing buckets | The bucket's own region, signed into every request; a wrong one gets a redirect, which JeffDrive refuses to follow and reports | Documented as supported; to be tested | A request for a missing key answers 403, not 404, when the key has no permission to list the bucket; a bucket name with dots fails the certificate check in bucket-name form, so those use path-style |
| Cloudflare R2 | Needs an account | Both: `<account>.r2.cloudflarestorage.com` with the bucket in the path, or the bucket as the first label | `auto` (documented; the other names are accepted as aliases) | To be tested | The endpoint holds the account id, so it is part of the setup preset |
| Backblaze B2 | Needs an account | Both | Taken from the endpoint (`s3.<region>.backblazeb2.com`, for example `us-west-004`) | To be tested | Application keys are limited to one bucket or all of them; the preset must say which |
| Wasabi | Needs an account | Both | The bucket's region, in the endpoint (`s3.<region>.wasabisys.com`) | To be tested | Charges a 90-day minimum for every object, so "history kept N days" has a price floor there |
| MinIO | **Not run** (see below) | Path-style; bucket-name form only if the server is told its domain | `us-east-1` unless the server is set otherwise | Documented as supported; not run | The community edition no longer ships images or binaries |
| Garage | **Yes**, v2.6.0, all 536 checks pass | Path-style, or bucket-name form if the server has a root domain set | Whatever the server's `s3_region` says (`garage` in its examples) | **Not honored**: a second `If-None-Match: *` write silently replaces the first (tested, and the server's PutObject code has no such check) | A suffix range on an empty object answers 206 with the range `0-18446744073709551615/0`; JeffDrive reads that as an empty object |

## What the Garage run measured

Garage 2.6.0 in docker on the same computer (127.0.0.1, plain http, one node, data on a RAM disk), driven by `drivebucket` through `S3Store` over libcurl:

- Round trips of 12 awkward keys (spaces, `+`, `%`, `&=?#`, `~`, accents, an euro sign, an emoji, 200-byte parts): all pass, with get, range, tail, exists, and delete.
- 5,000 keys put one by one in about 4 s; one list of all 5,000 (6 pages) in 0.1 s; a list that starts after a given key, a short limit, and a prefix inside the pile are all right.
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

## What comes next (not in this slice)

Multipart and resumable uploads (a 64 MB object is one request today, held whole in memory, and an interrupted put starts over), the request budget, speed limits, "Test This Bucket" in the app, bucket versioning settings, and the four hosted services' accounts. A proxy setting (a company network) will need an explicit option, since the environment's is ignored on purpose.
