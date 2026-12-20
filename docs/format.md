# JeffDrive format

This note says exactly how JeffDrive lays out what it stores, so that another program can read or write the same drive. It grows as the engine is built. So far it covers cutting files into pieces, naming them, packing them into objects, and the journals and the rules for putting them together. Encryption, including sealed packs, is described in its own section.

All numbers are unsigned. "Byte" means 8 bits. KB and MB here are 1,024 and 1,048,576 bytes.

## Cutting a file into pieces

A file is read from its first byte to its last and cut into pieces. The cut points depend only on the bytes of the file, never on how the file was read.

Constants:

| Name | Value |
|---|---|
| minimum piece | 262,144 bytes (256 KB) |
| normal size | 786,432 bytes (768 KB) |
| maximum piece | 4,194,304 bytes (4 MB) |
| window | 64 bytes |
| strict mask | the top 21 bits of a 64-bit value (`0xFFFFE00000000000`) |
| loose mask | the top 19 bits of a 64-bit value (`0xFFFFF80000000000`) |

The target average piece size is about 1 MB. The measured average on random data is about 1.07 MB.

**The gear table** has 256 entries of 64 bits. Entry *i* is the *i*-th output (counting from 0) of SplitMix64 started from the seed `0x4A65666644726976`:

    state = seed
    for each entry:
        state = state + 0x9E3779B97F4A7C15          (mod 2^64)
        z = state
        z = (z xor (z >> 30)) * 0xBF58476D1CE4E5B9  (mod 2^64)
        z = (z xor (z >> 27)) * 0x94D049BB133111EB  (mod 2^64)
        entry = z xor (z >> 31)

**The rule.** Start a piece at its first byte, with a hash *h* of 0. For the byte at offset *i* from the start of the piece (the first byte is offset 0):

1. If *i* is less than minimum minus window (262,080), the byte is not hashed.
2. Otherwise update the hash: `h = (h << 1) + gear[byte]`, modulo 2^64.
3. Let *len* = *i* + 1, the length the piece would have if it ended with this byte. If *len* is less than the minimum, go on to the next byte.
4. Use the strict mask if *len* is less than the normal size, the loose mask otherwise. The piece ends with this byte if `(h and mask) = 0`, or if *len* equals the maximum.
5. When a piece ends, the next piece starts at the following byte with *h* reset to 0.

The file's last piece ends at the end of the file, whatever its length. A file shorter than the minimum is one piece, and an empty file has no pieces.

Because the hash is shifted left one bit per byte, a byte stops affecting it after 64 bytes. Whether a cut falls at a given place therefore depends only on the 64 bytes before it (and on the piece's length so far), which is why an edit in one place leaves the cuts far away unchanged.

## Fingerprints

A piece's fingerprint is the SHA-256 hash of its bytes: 32 bytes, written as 64 lowercase hexadecimal digits where a name is needed. For example, the fingerprint of the three bytes `abc` is `ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad`.

This is the fingerprint of a drive with encryption turned off. A drive with encryption on uses a keyed fingerprint instead (see Encryption).

## Packs

A pack is one object that holds many pieces, so that a hundred thousand small files are a few thousand uploads. All integers are little-endian. A pack is three parts, one after another:

1. **The data area:** the bytes of its pieces, one after another, with nothing between them.
2. **The index:** one 44-byte entry per piece: the 32-byte fingerprint, the 8-byte offset of the piece from the start of the pack, and the 4-byte length of the piece.
3. **The trailer:** 32 bytes, the last 32 bytes of the object:

| Bytes | Field |
|---|---|
| 0 to 7 | index offset: where the index starts (this is also the size of the data area) |
| 8 to 11 | entry count |
| 12 to 15 | entry size: 44 in version 1 |
| 16 to 19 | format version: 1 |
| 20 to 23 | reserved: 0 in version 1 |
| 24 to 31 | magic: the eight bytes `4A 44 50 41 43 4B 1A 0A` ("JDPACK", then 1A and a newline) |

**A pack's key** in the bucket is `packs/` followed by the SHA-256 of the whole pack (all three parts), as 64 lowercase hexadecimal digits. Two computers that build the same pack therefore write the same object under the same key.

**Writing.** Pieces are added in the order they are cut, skipping any piece whose fingerprint is already stored or is already in the pack. When the data area reaches 16 MB (16,777,216 bytes) or the pack holds 1,048,576 pieces, the pack is sealed: the index and trailer are appended and the pack is uploaded. A piece is never split between packs, so a pack can be up to 4 MB over the target, and the last pack of a run can be small. Pieces are 1 byte to 4 MB long.

**Reading many pieces.** A reader that wants many pieces groups them by pack. When the pieces wanted from one pack add up to more than a third of the pack's size, it may read the whole pack in one request and cut the pieces from it; otherwise it reads byte ranges, and may merge ranges that touch or lie within 64 KB of each other into one request. This is only a choice of requests: each piece is checked against its fingerprint as below.

**Finding packs.** A reader learns the names of packs from the batches it reads (see "Announcing packs" under Journals), and lists `packs/` only as the last step there. It never needs to list `packs/` to start up.

**Reading.** To find a piece, a reader needs the pack's index, and gets it with two byte-range requests, without downloading the pack: first the last 32 bytes (a request for the last 32 bytes also tells the object's total size), then the index. A reader must check everything it reads before using it, since a pack comes from a bucket and may be damaged:

- The object is at least 32 bytes, the magic matches, the version is one it knows, the reserved field is 0, and the entry size is the one the version defines.
- The index offset is not past the start of the trailer, the entry count is at most 1,048,576, and the index occupies exactly the bytes between the index offset and the trailer: count times entry size equals the distance from the index offset to the trailer.
- For every entry, the length is from 1 to 4,194,304, and the piece lies inside the data area: the offset is not past the index offset, and the length is not more than the distance from the offset to the index offset. (Compute it that way, not as offset plus length, which can wrap around in 64 bits.)
- A piece read from the pack is used only if the SHA-256 of its bytes equals its fingerprint.

A reader that finds any of these wrong treats the pack as damaged and does not use it. It may still use the other packs.

**One piece in several packs.** The same fingerprint may appear in more than one pack: two computers may have stored the same piece at once, and a writer stores a piece again when every pack that claims it has failed the check above. A reader may use any location whose bytes match the fingerprint, and should keep every location it learns of rather than only the first, because an index entry is only a claim and the bytes under it may be wrong or may have decayed. A reader that finds a location whose bytes do not match notes it as bad, and does not rely on it for that piece again; a writer treats a piece whose every location is bad as not stored. A later version of this format may add per-piece data to each entry (a larger entry size) and will change the version number to say so.


## Journals

**The rule: no two computers ever write the same object.** Each computer (a "device") has a random 16-byte id, written as 32 lowercase hexadecimal digits where a name is needed, and a display name. It writes only under its own id, and it never replaces a journal object. A computer learns the state of the drive by reading every device's journal.

**Journal key.** A device's *n*-th batch (*n* starts at 1) is the object

    journal/<device id, 32 hex digits>/<n as 12 decimal digits, zero-padded>

for example `journal/00112233445566778899aabbccddeeff/000000000042`. The keys of one device sort in sequence order. Sequence 0 and numbers past 999,999,999,999 are not used. A reader lists a device's batches after the last one it has and takes them in order; **it stops at the first missing number**, because that batch has not arrived yet and the later ones wait for it.

**The clock.** Each batch carries a Lamport clock value. A device's next batch carries one more than the largest clock value in any batch it has read, its own included, so a batch always has a larger clock than every batch whose changes it knew about. The first batch of a new drive has clock 1. A reader refuses a batch whose clock is above 2^62 (4,611,686,018,427,387,904), and one whose sequence is above 2^62, so that a forged value cannot make the next clock wrap around to 0. Wall-clock time in a batch is for people (the date in a conflict name, Version History, "restore to a day"), never for deciding anything except the "state as of a time" below.

### Paths

A path is UTF-8 text, relative, with parts separated by `/`. The rules are the same on every system, because a path written by one computer is restored by all of them:

- At most 4,096 bytes in all, at most 64 parts, and at most 255 bytes in a part.
- No part is empty, `.`, or `..`.
- No character is a control character (U+0000 to U+001F, U+007F, U+0080 to U+009F). The text must be well-formed UTF-8 (no overlong forms, no surrogates, nothing above U+10FFFF).
- No part contains any of `\ : * ? " < > |`.
- No part ends in a dot or a space.
- No part is a reserved device name on Windows: CON, PRN, AUX, NUL, COM1 to COM9, or LPT1 to LPT9, compared without regard to case, with or without an extension (`aux`, `Aux.txt`, and `AUX.tar.gz` are all refused).
- No part starts with `.jd-`: the engine keeps those names for its own temporary files.

A writer and a reader both check this; a batch with a bad path is refused whole. A computer whose folder holds a name that breaks these rules does not publish it; it counts it and goes on.

### The batch

All integers are little-endian and unsigned unless said to be signed. A string is a 4-byte length followed by that many bytes. A batch is one object:

| Field | Size | Notes |
|---|---|---|
| magic | 8 | the bytes `4A 44 4A 52 4E 4C 1A 0A` ("JDJRNL", then 1A and a newline) |
| format version | 4 | 5 (a writer always writes 5; 2, 3, and 4 are still read: 2 as marks 0 and no replaced versions, 3 with no Free section) |
| device id | 16 | must equal the id in the key |
| sequence | 8 | at least 1 and at most 2^62; must equal the number in the key |
| clock | 8 | at least 1 and at most 2^62 |
| wall-clock time | 8 | signed, milliseconds since 1970-01-01 UTC |
| device display name | string | 1 to 256 bytes, UTF-8, no control characters |
| change count | 4 | at most 100,000 (a writer writes at most 10,000 and splits longer lists across batches) |
| the changes | | one after another |
| pack count | 4 | at most 1,024 |
| pack names | 32 each | the packs this batch announces (below) |
| Free count | 4 | **version 4 and 5** (a version 2 or 3 batch ends after the pack names): at most 100,000 (a writer writes at most 10,000), and at most the bytes that remain divided by 6 |
| Free records | | one after another (below) |

A change starts with a 1-byte kind and the path as a string, then:

* **put** (kind 1): the base (28 bytes, below); marks (1); the number n of replaced versions (2, at most 4,096); n replaced versions (28 bytes each, written as a base; see "Heads"); file size (8); modification time (8, signed, milliseconds since 1970 UTC); flags (1: bit 0 is the executable flag, other bits 0); piece count (4); then for each piece its 32-byte fingerprint and 4-byte length. Each length is 1 to 4,194,304 and the lengths add up exactly to the file size. An empty file has size 0 and no pieces.
* **delete** (kind 2): the base (28 bytes); marks, n, and the n replaced versions, as in a put.
* **folder** (kind 3): nothing more. A folder change has no base, no marks, and no replaced versions.

The **base** names the version of a path that the writing device had in its state when it made the change: 16 bytes device id, 8 bytes sequence, 4 bytes index. "No base" is 28 zero bytes (sequence 0 with everything else 0; any other form with sequence 0 is refused). The id of a version is (device id, sequence, index), where the index is the change's position in its batch, counting from 0. A rename is a delete plus a put.

**Announcing packs.** After its changes, a batch carries the names of the packs its writer finished uploading since the batch before it (or since it began, for its first batch): the 32 bytes that follow `packs/` in each pack's key, that is, the SHA-256 of the pack. A writer writes the name of a pack down before it writes any batch that could name a piece in it, keeps the names of packs not announced yet, and puts them in its next batch, at most 1,024 in one (more wait for the batch after). A writer announces a name once, but a reader must accept a name more than once, and a name of a pack that is not there. A reader that learns of a batch learns of its packs: it reads a pack's trailer and index (the two requests of "Reading" under Packs) when it needs a piece that is in none of the packs it has read, and not otherwise. The names are a hint from a holder of the drive key and grant nothing: a piece is used only if its bytes match its fingerprint, wherever the reader found the pack. A pack that is announced and missing or damaged is handled as a damaged pack is (see Packs). A reader that needs a piece that is in no pack it has read or been told of (the batch that announced the pack is damaged, or its writer stopped before it wrote the batch) may list `packs/` and read the index of each pack it does not know, as a last step; a reader that checks the whole drive does that list too.

**Free records (version 4).** A Free record says "this computer no longer holds the bytes of this path". Each record is a 1-byte kind (only 1, Free, exists) and the path as a string (a valid path, at most 4,096 bytes). The records follow the pack names, after a 4-byte count; a version 4 (or 5) batch always has the count, even if it is 0. A version 2 or 3 batch has no Free section. Until the stamp (below) a writer with no records wrote version 3 and one with records wrote version 4; a writer now writes version 5 for both. A batch may have Free records and no changes at all (its change count is 0); it still takes a sequence number and a clock value like any batch. In one batch the changes apply first, then the records. The records are not versions: no rule of the shared state (Version History, Deleted Files, restore to a day, export, conflicts) acts on them, and another computer's reader ignores them for the shared view. A path may appear more than once in a batch, in any order; a reader keeps the order written and a writer should not repeat a path. A reader refuses the batch (as damaged) when the count is over 100,000 or more than the bytes left can hold, a record is cut short, a kind is not 1, a path is not valid, or any bytes remain after the last record. A version above 5 is not read. A build that reads only versions 2 and 3 treats a version 4 batch as damaged and stops reading that computer, as for version 3 above.

**The stamp (version 5).** A version 5 batch has exactly the layout of version 4, with the Free section always present (a count of 0 when there are no records); only the number differs. A writer writes version 5 in every batch, whatever it carries; it no longer writes versions 3 or 4. The number is a stamp: "the computer that wrote this knows about the cleanup of old versions". A reader reads versions 2 to 5. A build that reads only versions up to 4 treats a version 5 batch as damaged and stops reading that computer (as for version 3 above), so every computer of a drive is upgraded together; that reading stop is all an older build does about a stamped batch, it does not stop writing. A computer that goes back to an older build after it has written version 5 batches would find its own journal damaged and take a new identity, as for version 3 above.

**Reading a batch** a reader must check every count and length against the bytes that remain before using it, never allocate from a number it has not checked (a count of 4,294,967,295 must fail quickly), refuse a batch whose header does not match its key, and refuse one with bytes left after the last pack name (after the last Free record, for version 4), and one whose pack count is over 1,024 or more than the bytes that remain can hold. A version other than 2, 3, 4, or 5 is not read. A version 2 batch reads as marks 0 and no replaced versions. A reader also refuses a batch (as damaged) with an n above 4,096, with n replaced versions that do not fit in the bytes that remain, with a replaced version whose sequence is 0, with the same replaced version twice in one change, or with more than 100,000 replaced versions in all its changes. The marks byte means nothing yet: no rule reads it, and a reader keeps it as written and writes it back as read (a batch is checked by encoding it again). A build that reads only version 2 treats a version 3 batch as damaged and stops reading that computer, so every computer of a drive is upgraded together; a computer must not go back to such a build after it has written version 3 batches (it would find its own journal damaged and take a new identity). A batch object is at most 128 MiB (see "Sealed journals"). A damaged batch is not used; the batches before it still are. A reader stops reading that one device's journal at the damaged batch, exactly as at a gap: the device's later batches wait, the damaged key is reported to the user, and every other device's journal is read as usual. A device whose own batch is damaged never writes that sequence number again; its next batch goes after the highest key it finds.

### Locking out older builds

A build that knows nothing of the cleanup of old versions could reuse a piece from its own local index after the piece's pack was deleted, and lose data. A deleting build therefore needs to know that no such build is on the drive. Three things serve that, and none of them deletes anything:

- **The key object version** (see "The key object"): a build that reads only version 1 refuses a drive whose key object is version 2. It stops a computer being set up on the drive, and a passphrase open, by an older build. It does not stop an older build that is already set up with the drive key in its settings (the usual way: it never reads the key object while it syncs). One that opens with a passphrase from the environment (`JD_PASSPHRASE`, a developer setting) reads the key object at every start, and is refused.
- **The stamp** (see "The batch"): every batch a current build writes is version 5. A computer is *stamped* when the batch under the highest sequence number among its journal keys (the newest, read by its own key, no list of the folder) opens and has version 5 or more, or when it has a valid stamp object (below) whose journal end is at or above that highest number. **All computers stamped** is true only if every computer of the drive is stamped. The computers are those that have a journal, those named in `roster/`, and those with a stamp object, less those that are retired. A computer whose newest batch cannot be read or opened (damaged, sealed under a key the reader does not have, a version it does not read) is not stamped, so "false" also means "not proven". A computer named in the roster that has no journal and no stamp object is NOT stamped (see below). A folder in `journal/` with no batch in it, that nothing else names, is not a computer. A drive with no computer at all is vacuously true. A store error is no answer, never "true"; so is a roster entry that cannot be read (it may name any computer). An older build that writes after the stamp has been written makes the newest batch of its computer version 3 or 4 again, so the check goes back to false.
- **The stamp object**: `stamp/<computer id as 32 hex digits>`. A computer with nothing to write cannot be stamped by a batch (an empty batch is refused), so every current build, when it opens a drive on which its own newest batch is not version 5, writes this object once: the 8 bytes `4A 44 53 54 4D 50 1A 0A` ("JDSTMP", then 1A and a newline), the protocol number 2 (4 bytes, little-endian), and the highest sequence of its own journal at that moment (8 bytes, little-endian, 0 for none): 20 bytes. On an encrypted drive it is sealed (purpose journals) with the key text as the associated data, like a roster entry. It is replaced by the same computer's next one and never written by another computer. It says "a current build opened the drive as this computer when its journal ended here". If an older build writes under the same identity afterwards, its batch is past the stamp and the computer is not stamped again until a current build opens the drive. A write that fails (a key that may not write there, no network) does not stop the open; the next open tries again. A reader asks for at most 1,025 bytes; a damaged stamp object is no stamp (the computer is simply not stamped).
- **The retired record** (O4, "This computer is gone for good"): `retired/<computer id as 32 hex digits>`. A person marks a computer that will never come back, and the cleanup stops waiting for it: not for a stamp, and not for a journal that cannot be read. The 8 bytes `4A 44 52 45 54 44 1A 0A` ("JDRETD", then 1A and a newline), the protocol number 2 (4), the sequence of the last batch of its journal that could be read then (8), and the service's time it was marked (8, signed seconds): 28 bytes; sealed like the stamp. Written once (a second mark leaves the first), never removed, and a damaged one retires nobody. A retired computer whose readable journal runs past the recorded number is active again, and the cleanup refuses. Its batches that can be read count for what is live as before; what it uploaded after its last good batch is in no batch that can be read, so those packs (named by no batch) stay for ever.
- **The protocol marker**: the object `protocol/2`, written when a drive's setting first needs every computer to know about cleanup. The 8 bytes `4A 44 50 52 4F 54 1A 0A` ("JDPROT", then 1A and a newline), then the protocol number 2 as 4 bytes, little-endian: 12 bytes. On an encrypted drive it is sealed (purpose journals, subkey 2) with the key text `protocol/2` as the associated data, like a roster entry, so a plain marker planted on an encrypted drive, or a marker under another drive's key, is damaged. It is written only if it is not there; an object already there counts as written. A reader asks for at most 1,025 bytes: not there means no marker, an object that is not a valid marker is damaged (never "no marker"). The marker is a statement about the drive, not a lock: nothing reads it yet.

**What this covers, and what it does not.** A computer is stamped by a batch or by its stamp object, so one that is switched on with nothing to write, and (through the retired record) one that is gone for good, no longer hold the check false for ever. A downgraded older build does not write on under its identity: it reads its own version 5 journal as damaged, takes a NEW identity (see "The stamp (version 5)"), and joins the roster when it first publishes. That identity has no batch and no stamp object, so the roster names it and the check is false: it is not invisible. (The earlier identity's stamped batch still counts as stamped; it no longer writes.) A batch of an older version can still end up on top of a computer's journal under the same identity (for example one a copied state folder wrote), and then the stamp object and the batch order decide, as above. The key objects (`keys/`) carry no computer's id at present (their locks are of two kinds, a passphrase and a recovery key); if a later version adds a lock for each person that names a computer, that computer counts like one in the roster. The stamp proves what a computer has written or been opened as, not which program runs there now: the cleanup does not delete on this check alone (the writer's half of the protocol is what protects a computer that does not read `gc/`).

### What a computer keeps locally

Not part of the bucket format, so another program may keep other files, but this is what the engine keeps in its state folder to start without reading the drive's history again. All of it can be thrown away: whatever is missing or fails its check is read from the bucket, and nothing is ever used in part.

- `cache/j-<device id>-<first>-<last>`: the batches of one computer from sequence *first* to *last*, each in its plain form (as under "The batch", after any opening of a sealed blob), one after another, with a SHA-256 of the whole file at its end. Files of one computer follow on from each other from sequence 1; more than 16 of them are joined into one. A file that fails its check, or does not follow on, is removed with the later ones of that computer, and those batches are read again.
- `cache/meta`: the computers it knows, and whether a refused request for a missing key has meant "not there" in this bucket, with a SHA-256 at its end.
- `cache/packs`: every pack read so far with each piece's fingerprint, offset, and length, and the packs found damaged or missing, with a SHA-256 at its end. Lost, it is rebuilt as packs are needed.
- `unannounced`: the packs this computer has uploaded and no batch of its own has announced yet. It is written when a pack is uploaded, before any batch can name it, and a pack leaves it when a batch that names it has been written.

At a start the computer folds its cache, then asks for each known computer's next batch (one request each, answered "not there" when nothing is new) and lists the journal folders once for computers it has not heard of. Before it first writes after a start it reads its own newest cached batch again from the bucket: if that batch is missing or different, the cache and the snapshot are set aside and its own journal is read in full. So is the case when a batch of its own already stands where its next one would go. A check of the whole drive reads every journal again.

## Encryption

This section is enough to read an encrypted drive. All numbers are little-endian. All encryption is done by libsodium; nothing here is a cipher of our own. A **drive key** is 32 random bytes made once, when the drive is set up. A **drive id** is 16 random bytes that name the drive. A **key number** is a counter that starts at 1; version 1 only ever has number 1, but a reader always picks the key by the number written in the object it is reading. A **lock** is a copy of the drive key encrypted under something a person knows: a passphrase or a recovery key.

### Subkeys

The drive key is never used directly. Four subkeys come from it with `crypto_kdf_derive_from_key`, using the 8-byte context `JeffDriv` (the letters, with no end mark) and these subkey ids:

| Id | Used for |
|---|---|
| 1 | sealing pieces |
| 2 | sealing journals |
| 3 | keyed fingerprints |
| 4 | the key object's lock list tag, and nothing else |

### Sealed objects

`seal` encrypts one byte string with `crypto_aead_xchacha20poly1305_ietf`, which also detects any change. A fresh random 24-byte nonce is made for every call and is stored in the result.

| Bytes | Content |
|---|---|
| 4 | magic `JDS1` |
| 4 | key number |
| 24 | nonce |
| rest | ciphertext followed by its 16-byte tag (so a sealed empty string is 48 bytes) |

The key is the subkey whose id is the **purpose** (1 pieces, 2 journals, 4 key object). The **associated data** is authenticated but not stored; the reader rebuilds it: the 16-byte drive id, the 4-byte key number, the one-byte purpose, then the caller's own bytes (for example the object's name in the bucket). So an object copied from another drive, opened for another purpose, or renamed in the bucket fails the check. A reader tells three failures apart: not sealed (shorter than 48 bytes, or no magic), unknown key number, and failed check.

### Keyed fingerprint

On an encrypted drive a piece's fingerprint is HMAC-SHA-256 (`crypto_auth_hmacsha256`) of the piece's bytes, with subkey 3 as the key. It is 32 bytes, the same size as the plain SHA-256 fingerprint a drive without encryption uses, so names and recipes keep their shape.

### Passphrase and recovery key locks

A passphrase becomes a 32-byte **lock key** with Argon2id (`crypto_pwhash`, algorithm `ARGON2ID13`) over the passphrase's UTF-8 bytes, a 16-byte random salt, a number of passes, and an amount of memory in bytes. The defaults are 3 passes and 256 MiB. The parameters are stored in the lock, so they are input from the bucket and are not trusted: a reader refuses fewer passes than 1 or more than 8, memory under 8,192 bytes or over 1 GiB, before it calls Argon2id at all. The slow step is also bounded by what one open call may spend, whatever the bucket holds: an object with more than 2 passphrase locks is damaged (version 1 writes exactly one) and is skipped before any derivation; one open call runs Argon2id at most once for each distinct (salt, passes, memory) and at most 2 times in all, across every object it examines. An object that would need a third run is treated as damaged.

A **recovery key** is 32 random bytes. Its lock key is `crypto_kdf_derive_from_key` of it with context `JeffRcvr`, subkey id 1. It already has full strength, so it needs no slow step.

A lock's sealed drive key is `crypto_aead_xchacha20poly1305_ietf` of the 32 drive key bytes under the lock key and a random 24-byte nonce, giving 48 bytes (32 plus the 16-byte tag). Its associated data is the drive id (16), the key number (4), and the lock's type byte (1).

**Recovery key text.** The 32 bytes are written in base32 using the alphabet `123456789ABCDEFGHJKMNPQRSTUVWXYZ`: the digit 0 and the letters O, I, and L are left out because they are mistaken for each other or for 1 (the 1 stays, since I and L are gone). 256 bits take 52 characters, the last carrying 4 zero padding bits. Two more characters follow, a 10-bit check: add up each character's value (its position in the alphabet, starting at 0) times its place number (1 for the first character, 2 for the second, and so on up to 52), then take the remainder after dividing by 1021. This check catches every single wrong character and every swap of two neighbors. The 54 characters are written in groups of 4 separated by hyphens, 14 groups with the last holding 2. When reading, case, spaces, hyphens, tabs, and line ends are ignored. A key of the wrong length, with a character outside the alphabet, with nonzero padding, or with a wrong check is refused as mistyped before any lock is tried.

### The key object

One object per version of the drive's lock list, named `keys/` + a 12-digit zero-padded sequence number + `-` + 16 lowercase hex digits (8 random bytes). It is at most 64 KB and holds at most 64 locks, of which at most 2 are passphrase locks; a reader treats anything bigger as damaged. A reader examines at most the 16 objects with the highest sequence numbers in one open call.

| Bytes | Content |
|---|---|
| 4 | magic `JDKO` |
| 2 | format version: 2 (1 is still read) |
| 1 | encryption: 0 none, 1 encrypted |
| 4 | reserved, zero (a reader refuses nonzero as made by a newer version) |
| 16 | drive id |
| 4 | key number (0 when encryption is none; any other number is damaged) |
| 2 | number of locks |
| 8 | sequence number: the same number as in the object's name |
| | the locks, each: 1 byte type, 4 bytes body length, the body |
| 32 | tag (encrypted only) |

**Versions, and locking out older builds.** Version 2 has exactly the layout of version 1; only the number differs. It exists to lock out builds that know nothing of the cleanup of old versions, which could otherwise reuse a piece that cleanup has deleted: a build refuses a key object whose version is higher than the highest it knows, on plain and encrypted drives alike, and does not fall back to an older object below it (the newest object counts; see "Which object counts"). The answer to the person is "This drive was set up by a newer JeffDrive. Update JeffDrive to open it." A build that reads versions 1 and 2 reads both; a build that writes writes 2. (The local pin cannot do this job: it lives in a computer's own state folder, which an older build never consults for anything the newer build wrote.)

**Upgrading an existing drive.** The first time a build that writes version 2 opens a drive for syncing (the device's `open()` with the option the app sets; a read-only use such as an export writes nothing), it looks at the newest key object, and only at that one. If it is version 1, and is read whole and (on an encrypted drive) its tag checks under this computer's key, the build lists the key objects again; if the newest is still the same object it writes a new one with the next sequence number at version 2, with every lock copied byte for byte and the tag made again with the drive key, lists once more, and then deletes the older objects that are this drive's and check under its key. The drive id and the drive key do not change. If anything else has appeared at that sequence or above in the meantime (another computer changing the passphrase at the same moment), the build writes nothing more, takes its own new object back, deletes nothing, and tries again at the next open, so a change of passphrase is never overwritten by an old lock. A newest object of a higher version is refused and nothing is written. A newest object that is damaged, whose tag does not check, that belongs to another key, or that cannot be read is not touched, and the build does not look below it: the upgrade does nothing, the drive opens as before, and no object the build could not check is ever deleted. (Version 0 was never written by any build; it is damaged, not newer.) Any failure of the upgrade other than a newer drive (a key that may not write under `keys/`, a store error) does not stop the drive from opening: it is logged, and the upgrade is tried again at the next open. If the program stopped after the write and before the delete, the version 1 object left behind is deleted at the next open that finds the newest object current. A plain drive that has no key object at all (made before plain drives had one) gets a version 2 object whose drive id and name are derived from a fixed text (nothing about such a drive is known; export names it "plain" for the same reason), so two computers that make it at the same moment write the very same object. From then on an older build, which knows only version 1, refuses to open the drive wherever it reads the key object (when a computer is set up on it, when it opens with a passphrase, when it exports). An older build that is already set up on the drive with its key in its settings reads no key object when it syncs, so this lock alone does not stop it; that is why a cleaner also requires every computer's newest batch to carry the stamp (see "Locking out older builds").

A drive with encryption none has no locks and no tag: the object ends after the sequence number. Lock types:

- Type 1, passphrase, body 100 bytes: salt (16), passes (4), memory in bytes (8), nonce (24), sealed drive key (48).
- Type 2, recovery key, body 72 bytes: nonce (24), sealed drive key (48).
- Any other type: a reader skips it by its length and keeps it unchanged when it rewrites the object. Later versions add a lock for each person.

The **tag** is HMAC-SHA-256 with subkey 4 over every byte before it, the sequence number included. A reader refuses (as damaged, and skips) an object whose sequence number inside differs from the one in its name, so an old object copied or renamed to a higher name does not count as newer. The key to check it is the drive key, which a reader has only after one lock opens. So the order is: read the object, open one lock, check the tag. A tag that fails means the lock list was altered (a lock added, cut out, or swapped) and the object is damaged. A lock whose sealed drive key does not open means the passphrase or recovery key is wrong; the two are different errors. (A flipped bit inside the very lock being opened looks like a wrong passphrase.)

**Which object counts.** The current object is the one with the highest sequence number that parses and whose tag checks after a lock opens. A higher object that is damaged is skipped and reported, not fatal. A higher object that is intact but whose lock will not open is not skipped: the passphrase is wrong for the drive as it now stands, even if an older object would have accepted it.

Anyone who can write to the bucket can make a drive unopenable: by planting key objects that are intact but whose locks open with nothing (the newest one then counts), by planting so many higher names that the real object falls below the 16 a reader examines, or by deleting the real key object. That is the same power as deleting the data, and the format does not try to prevent it. What it does is make it plain: the app reports "the newest key object in the bucket does not open with this passphrase or recovery key", never "wrong passphrase", because a typing mistake is only one of the possible causes.

**Going back.** A device keeps the highest key object sequence number it has opened in its pin (below). If it is later handed a drive opened from a lower one, which is what happens when the newest key object is deleted so that an older one becomes current, it refuses to open, before it reads or writes anything in the bucket. A normal change of passphrase writes a higher number and moves the pin up.

**Changing the passphrase** writes a new object with the next sequence number (above every number in the bucket, damaged ones included), with a new passphrase lock and every other lock copied byte for byte, then deletes the older key objects. Nothing else in the bucket changes, and the drive key stays the same. If the program stops between the write and the delete, the new passphrase already works. The old passphrase stops being a danger only once the old object is gone: a reader always uses the newest object, but until the delete happens the old object still opens with the old passphrase for anyone who can read it directly. A new recovery key is made the same way, replacing the recovery lock.

### Sealed packs (version 2)

A pack on an encrypted drive has the same three parts as a plain pack, in the same order, and is found the same way (the last 32 bytes, then the index). Only the content differs. All integers are little-endian.

1. **The data area.** Each piece is sealed on its own (see "Sealed objects") with purpose 1 (pieces). The associated data is the piece's 32-byte keyed fingerprint (the fingerprint of the plain piece, see "Keyed fingerprint"), so a sealed piece opens only under the fingerprint it was made for. A sealed piece is its plain length plus 48 bytes. The sealed pieces follow one another with nothing between them.
2. **The sealed index.** The plain index is the same list as in version 1: one 44-byte entry per piece (32-byte keyed fingerprint, 8-byte offset, 4-byte length), where the offset and length are those of the *sealed* piece in the pack. The whole list is sealed as one blob with purpose 1 (pieces; the associated data keeps it apart from a piece). The associated data is the 8 bytes `JDPACKIX`, the 8-byte index offset (little-endian, the same number as in the trailer), and the 4-byte entry count, so an index copied onto another pack, even one with the same count, does not open. The blob is the count times 44, plus 48 bytes.
3. **The trailer.** 32 bytes, plain (not sealed), so that a reader finds the index with one request for the last 32 bytes. Same layout as version 1, with these meanings:

| Bytes | Field |
|---|---|
| 0 to 7 | index offset: where the sealed index blob starts (also the size of the data area) |
| 8 to 11 | entry count: the number of pieces, which is also the number of 44-byte entries inside the blob |
| 12 to 15 | entry size: 44, the size of an entry *inside* the blob |
| 16 to 19 | format version: 2 |
| 20 to 23 | reserved: 0 |
| 24 to 31 | magic, as in version 1 |

The sealed index blob must fill exactly the bytes between the index offset and the trailer, so the distance from the index offset to the trailer equals count times 44 plus 48. A reader checks this, and that the count is at most 1,048,576, before it asks for the index, so the request size comes from a checked number. A sealed piece's length is from 49 to 4,194,352 bytes (a piece of 1 byte to 4 MB, plus 48); the piece must lie inside the data area, as in version 1.

**A pack's key** is `packs/` plus the SHA-256 of the whole object as stored (the sealed bytes, trailer included), 64 lowercase hexadecimal digits. Anyone can check a pack against its name without the key. Two computers that seal the same pieces make different packs, because every seal uses a fresh random nonce; the bucket then holds both, and the piece is in two packs, which a reader already handles (see "One piece in several packs").

**Writing.** As in version 1, with the fingerprint keyed and the data area counted in sealed bytes: a pack is put when its data area reaches 16 MB (16,777,216 bytes) of sealed pieces or 1,048,576 pieces.

**Reading.** To open a piece a reader fetches its sealed bytes by range, opens them with purpose 1 and the keyed fingerprint as associated data, and then computes the keyed fingerprint of what came out and compares it with the fingerprint it wanted. A piece that does not open or does not match is a bad location, exactly as a plain piece that fails its hash is.

**What is authenticated.** Every sealed piece (its contents, its fingerprint, the drive, the key number, and the purpose), and the index (all entries, the count, the drive, the key number, and the purpose). The trailer is not sealed; it holds no secret, and a changed trailer is caught because the index or a piece then fails to open, or the sizes do not add up. The pack as a whole is checked only by its name (the SHA-256 of its bytes), which anyone can recompute; no key is needed for that.

**Refusals.** The two kinds are never mixed:

- On an encrypted drive, a pack whose version is 1 is damaged and is not used.
- On a plain drive, a pack whose version is 2 is damaged and is not used.
- A sealed index or piece that does not open (a flipped bit, the wrong drive, the wrong fingerprint) is damaged: for an index, the whole pack is not used and the other packs still are; for a piece, that location is bad and the next location of the piece is tried.
- A sealed index or piece made with a key number the reader does not have means the pack cannot be used by this reader. It is reported apart from damage, because a newer version of the program may hold the key.
- Every size read from the bucket (count, index length, piece length) is checked against the limits above and the size of the object before any buffer is made.
- A pack object is at most 96 MiB (the biggest a writer makes is under 64 MiB: a data area of 16 MiB plus one piece, an index of at most 1,048,576 entries, and the trailer). A reader that wants a whole pack asks for 96 MiB plus 1 byte at most; a longer pack is damaged and is never fetched whole. A trailer on an object longer than that is refused without reading the index.

**What the storage service can still see.** It cannot read file contents, names, or folder structure, and it cannot tell whether two pieces are equal across drives (fingerprints are keyed per drive). It can see how many objects there are and when each is written, how large each pack is, and, from the byte ranges a reader asks for, where one piece ends and the next begins, so every piece length to within the 48 bytes of sealing. From the pattern of writes and reads it can guess when files change and roughly how big they are. Anyone who can write to the bucket can delete or replace objects; sealing detects a changed pack or piece but cannot prevent a deletion.

### Sealed journals

On an encrypted drive each batch object is one sealed blob (see "Sealed objects"; purpose `Journals`, subkey 2) whose plain content is exactly the batch described under "The batch". The **associated data** is the object's full bucket key as text, `journal/<device id, 32 hex digits>/<12-digit sequence>`, so a batch copied to another name, another device's folder, or another sequence number does not open. A reader still checks that the device id and sequence inside the opened batch equal the ones in the name. A batch object is at most 128 MiB, sealed or not (a writer's biggest batch without long recipes is 10,000 changes with 4,096-byte paths, about 42 MB, and a writer refuses to write more than the limit). A reader asks for 128 MiB plus 1 byte at most, and a longer object is damaged exactly like any other damaged batch.

A reader refuses (the batch is *damaged*, with the same effect as any damaged batch: it stops that one device's journal and the batches after it wait; other devices go on) when:

- the drive is encrypted and the object is not sealed (a plain batch planted in the journal, whose changes are never applied);
- the drive is plain and the object is sealed;
- the object does not open (a flipped bit, another drive's key, a changed name);
- the key number in the object is not one the reader has. This is damage too, but it is reported apart ("unknown key"), because a newer version of the program may hold that key.

Sizes are checked against the limits of the batch format before any buffer is made from a number in the bytes.

**What the storage service can still see.** The device ids and sequence numbers (they are in the keys), how many batches each device has and when each was written, and the size of each batch to within the 48 bytes of sealing, which tells roughly how many changes it holds. It cannot see paths, file names, device display names, recipes, or modification times.

**The pin.** A computer's own protection against a downgrade is not part of the bucket format. At its first open a device writes a small file, `pin`, in its state folder with the drive id (or just "plain"), whether the drive is encrypted, and for an encrypted drive the highest key object sequence number it has opened ("sequence N"; a pin without that line counts as 0, and the line is added at the next open). At every later open it compares that with what it was handed, and refuses to open, before it reads or writes anything in the bucket or the folder, if the pin says encrypted and it is given no keys or the keys of another drive, or if the pin says plain and it is given keys. A state folder made before pins existed is taken to be a plain drive. A pin that exists but cannot be read or understood is a refusal, never a reason to write a new one. For the same reason, a secret never opens a key object that says "encryption: none" (that is a distinct "not encrypted" answer); a plain drive is opened only by an explicit call.

## Putting journals together

The state of the drive is a pure function of the **set** of batches read: two computers that have read the same batches get the same state, whatever order they read them in. Nothing is written to settle a conflict. A batch read twice counts once.

**Order of versions.** Versions are ordered by (clock of their batch, device id compared as 16 bytes, sequence, index). Everything below that says "earliest" or "latest" means this order.

**Which bases count.** A base counts only if the version it names has been read **and** sorts before the version that names it. A base that names a version not read yet counts for nothing for now; when that batch arrives, the state is exactly what it would have been had it been there from the start. (The second condition costs an honest device nothing, since it wrote the base after reading it, and it makes a crafted loop of bases harmless.) A base may name a version of a different path; that is how a conflict copy is kept or deleted (below).

**Which references count.** A put or delete refers to other versions by its base and by its replaced versions. A base **counts** if the version it names has been read and sorts before the owner (by clock, then device id, then sequence, then index); it may be at another path (a keep). A replaced version **counts** if it has been read, is at the owner's path, and sorts before the owner by the same full key. One that does not count now (unread, at another path, or sorting after the owner or equal to it, which includes the owner itself) counts for nothing, and counts later if it is read later. Duplicate ids, and ids of the owner's own batch, are accepted and follow these rules. A replaced version never gives its owner a base.

**Heads.** A put or delete version is *superseded* if any version that counts names it as its base or among its replaced versions. The put and delete versions of a path that are not superseded are its **heads**. Folder changes are never heads and never superseded. A copy head that a writer could not name is treated as a copy, not as hidden: a put may name it only below its base's key, and a delete never names it.

**What a writer names.** A put or delete names among its replaced versions only put heads whose bytes (same size, same pieces in the same order) equal those of its own base, and which are *hidden* (neither the file at the path nor a conflict copy: dropped by rule 1 below, or beaten by an earlier head with the same content) or, for a put only, have a key below its base's. A delete never names the file at the path or a conflict copy: key order does not say what its writer had read. A change with no base names nothing, and so does a change whose base is at another path (a keep). A put with no base, at a path where the state has no file and has a delete head, takes the delete head with the lowest key as its base (a restore, or a file made again); it names nothing. One change names at most 4,096 versions (the lowest keys), and one batch carries at most 100,000. A writer chooses every name of a publish from the state it read, before it writes the first batch of that publish.

**The state of a file path.**

1. Take the heads that are puts. Drop every put head that has the same content (same size and the same pieces in the same order; the modification time and flag do not matter) and the same base as a superseded put at the same path (no base on both counts as the same base): it is the same edit made twice (two computers that started with the same file, or made the same change), and the path has moved on from it. Also, if no delete version exists at the path (superseded or not), drop every put head that has no base that counts and has the same content as any superseded put at the same path: a put with no base says "I found this file and know nothing of its past", so when its bytes are those of a version the drive has already moved on from, it is a stale copy of that version, not a new edit, and it must not outrank what replaced it. For example, a computer publishes a file as version V, loses its records, takes a new identity, and publishes the same bytes again with no base; another computer then edits V into P. The new put is dropped, and P keeps the name instead of becoming a conflict copy of a file that nobody edited at the same time. Or an unrelated computer happens to create the same old bytes at that path: it is treated as holding the old version, and it receives the current one. The bytes of a dropped put stay in the path's history. With a delete at the path (superseded or not) this second rule does not apply, because a restore of a deleted file, or someone making it again, looks the same; so a stale copy can still bring back a deleted file. The rule also does not help when the later edit was made from the stale copy itself, or when the stale copy has a base: both heads are kept, the earlier one keeps the name, and the other is a conflict copy. If this would drop every put head, drop none. Of the heads left with the same content, keep only the earliest. A delete never beats a put: if any put head remains, every delete head is ignored. (If no put head remains, the path has no file.) Delete heads never show, so the rule needs no word for them. The rule looks only at which versions are superseded and at the bases, which depend on the set of batches and on nothing else, so the order of reading cannot change the result.
2. The earliest remaining put head keeps the path. Each other one is a **conflict copy**.

**Conflict copies** are files in the state, marked as copies, each recording the version it is and the path it was a head of. Their name is the original path with the last part changed: split the last part into stem and extension (the extension is from the last `.` to the end, unless that dot is the first character of the part or the last character of the path, in which case there is no extension), and write

    <directories>/<stem> (changed on <device name>, <YYYY-MM-DD>)<extension>

where the device name is the display name in the copy's batch with each of `/ \ : * ? " < > |` replaced by `_`, and then cut to at most 64 bytes (at a character boundary, never inside a UTF-8 character), and the date is the UTC date of that batch's wall-clock time. A year outside 0001 to 9999 has no four-digit form: the date is then written as the nearest limit, `0001-01-01` or `9999-12-31`. If that name is taken, write ` 2`, then ` 3`, and so on after the closing parenthesis and before the extension, until it is free.

**Names that would be too long.** The name must still be a path (see Paths). If its last part would pass 255 bytes, or the whole path 4,096, take bytes off the end of the stem (the part before the extension), at a character boundary, until it fits; the ` 2`, ` 3` numbers count toward the length, so a numbered name is cut as far as it needs. The directories and the extension are never changed. If the name does not fit even with an empty stem (the directories alone, or the extension, leave no room), the copy is left out of the state, and the state counts it in "copies that could not be named". The same rule gives the name of an entry moved aside by a folder (below). Every computer cuts the same way, so every computer names the same copies. A name is taken if a path has a file in the state (not a copy), or an earlier copy has it. Copies are named in the order of their versions, after every real path is settled, so every computer gives the same names.

A computer that keeps a conflict copy writes a put at the copy's path with the base set to the copy's version; one that deletes it writes a delete at the copy's path with that base. Either makes the version at the original path superseded, and the conflict is over. Until someone does one of these, the other head stays a head, so an edit of the winner alone makes a new conflict, and the older head, which has the earlier clock, takes the path back.

**When the user changes the original path.** A computer whose user edits or deletes the file at a path that has conflict copies writes the keeps first, in the same batch as the edit or delete: for each copy, a put at the copy's path with the copy's own contents and the base set to the copy's version. (A copy whose own path the user changed in the same round is left out: that change settles it.) After an edit, the original path holds the edit and each copy is an ordinary file at its conflict name. After a delete, the original path has no file and each copy is still an ordinary file at its conflict name; without the keeps, the losing version would be the only put head left, would take the original path back, and the copy would vanish.

**A file under a file's name.** A name cannot be a file on one computer and a folder on another, so after the conflict copies above are named, the state is adjusted once more. An entry (a file or a conflict copy) at path P is **shadowed** if any other entry lies under `P/` (its path starts with P and a `/`). Only entries count: a folder record never shadows a file, and a folder record at P, or at any path below P, is ignored while an entry holds the name P (see Folders). Take every shadowed entry out of the state, then put each back, in the order of its version, at the conflict name worked out from its present path P exactly as for a conflict copy (`<directories>/<stem> (changed on <device name>, <date>)<extension>`, with the device name and date of the batch of that version), marked as a copy of that version. Its `conflictOf` is P (an entry that already was a copy keeps its own). A name is taken here if it is a file in the state or if any entry lies under it; the ` 2`, ` 3` rule is the same. Shadowing is found from the state before this step, so a file `a`, a file `a/b`, and a file `a/b/c` give copies for both `a` and `a/b`, in the folder that holds them. P is then a folder. If the entries under P go away, the file is not shadowed any more and returns to P. Nothing else changes: an untouched copy is never journaled, and a computer that edits, deletes, or renames the copy writes a put or delete at the copy's path with the base set to the copy's version, which supersedes the version at P for good.

**Folders.** A path has an explicit folder record if, among its folder changes and its delete changes (all of them, superseded or not), the latest is a folder change. The folders of the state are the explicit records (leaving out any at or below the name of an entry), every folder that contains a file of the state (copies included), and the parents of all of these, at every level up to the top (a record for `a/b/c` makes `a` and `a/b` exist too). A delete of a folder path therefore removes only the explicit record; the files inside go away by their own deletes.

**State as of a time.** The same computation using only the batches whose wall-clock time is at or before the moment. (A batch with a skewed clock is simply in or out; versions that name a base outside the set count as having no base.)

**History of a path** is every version (put, delete, and folder) written for the path, in version order, with the device name and wall-clock time of its batch.

## Checkpoints

A computer that joins a drive, or has lost its state folder, would read every batch of every computer once: on an old drive, tens of thousands of requests. A **checkpoint** is one object that holds the batches of every computer up to a stated one, so a joiner reads that object and only the batches after it. It holds nothing the journals do not: **the state of a drive is a function of the set of batches** (see "Putting journals together"), so a checkpoint is simply that set, up to a position in each journal, in one object. Every version, superseded one, history entry, pack announcement, clock value, and display name is in the batches, so folding the batches after the checkpoint on top of it gives exactly the state that folding every batch would. A checkpoint is a cache: it is never trusted over what a computer has itself, and one that fails any check is skipped, never an error.

**Key.** `checkpoint/<total as 12 decimal digits, zero-padded>-<writer's device id, 32 lowercase hex digits>`, for example `checkpoint/000000001900-00112233445566778899aabbccddeeff`. The total is the sum of the positions in the object (at least 1), so a plain sort of the names puts the most complete one last. It is written with an exclusive create (`putIfAbsent`); two computers writing at once write different names. A name that is not exactly this form is ignored.

**Body.** Integers are little-endian and unsigned, as under "The batch".

| Field | Size | Notes |
|---|---|---|
| magic | 8 | the bytes `4A 44 43 4B 50 54 1A 0A` ("JDCKPT", then 1A and a newline) |
| format version | 4 | 1. Any other version: the checkpoint is skipped |
| computer count | 4 | 1 to 65,536, and at most the bytes that remain divided by 24 |
| positions | 24 each | for each computer: device id (16), then its position (8): the sequence of the last batch of that computer the object holds, 1 to 999,999,999,999. Computers are in ascending order of device id (compared as 16 bytes), each at most once |
| batches | | for each computer in the order listed, its batches 1 to its position in sequence order, each as a 4-byte length and then the batch exactly as under "The batch" (plain: never sealed inside, even on an encrypted drive). The device id and sequence inside must be the ones in the position list |
| digest | 32 | SHA-256 of every byte of the body above |
| signature | 4 + n | a 4-byte length n (at most 65,536) and n bytes. Version 1 writers write n = 0. It is room for a later version in which several people share a drive: a reader of this version skips the field and does not check it |

Nothing may follow the signature. The positions must add up to the total in the key. A checkpoint holds at most 4,000,000 changes in all (a Free record counts as one change), and the whole object is at most 128 MiB sealed or not, as for a batch (a writer that would pass either does not write one, and counts that).

**Sealing.** On an encrypted drive the body is one sealed blob (see "Sealed objects"; purpose `Journals`, subkey 2) with the object's full bucket key as text as the associated data, so a checkpoint copied to another name does not open. A plain drive's checkpoint is the body itself. As for batches and packs, the wrong kind for the drive is refused: an unsealed object on an encrypted drive, and a sealed one on a plain drive (it does not start with the magic).

**Writing.** After a publish or a pull, a computer writes a checkpoint of everything it has read (each computer's batches 1 to the last it has read; a computer that has a gap is not written) when at least 500 batches, summed over computers, have been read since the newest checkpoint it knows of (the one it loaded or wrote, or the highest name in the one list it makes just before it would write), and it has not written one in the last 24 hours. Both numbers are options of the engine (`checkpointEveryBatches`, `checkpointEveryMs`) that tests lower. The time of the last write is kept in the state folder (`checkpoint-time`). After a write, the computer lists `checkpoint/` and deletes its own checkpoints other than its newest two; it never deletes another computer's.

**Reading.** A computer with no journals of its own (no local journal cache, and none of its own batches in its snapshot) does one list of `checkpoint/` and looks at the four highest names that are exactly in the form above, highest first. For each: get it (at most 128 MiB plus one byte is asked for; a longer one is damaged); open it, check the key, the magic, the version, the counts against the bytes that remain before any allocation, the lengths of the batches, every batch (it must decode, with its own device id and sequence), the digest, the positions against the name, and that nothing follows; then, for each computer in the list, **read the batch at its position from the journal and require it to be byte for byte the one in the checkpoint**. That last check is what refuses a checkpoint that is ahead of the journals (a bucket restored from an older copy) or of another drive's history. The first checkpoint that passes everything is folded in; the computer then reads each listed computer's batches after its position, a computer not in the list from its first batch, and lists the journal folders for computers it does not know, as at any start. A checkpoint that fails any check is skipped; if none of the four passes, the journals are read in full. A computer that has journals of its own never reads a checkpoint. A check of the whole drive (`verify`) reads every journal and compares the newest checkpoint with what it read, and reports a mismatch.

**What a checkpoint does not do.** A reader that holds the drive key trusts it as far as it trusts the journals; there is no signature yet. A checkpoint cannot hide a batch from a joiner: the joiner still lists the journal folders and reads every batch after each position. A checkpoint that omits a computer, or stops before a computer's later batches, only makes the joiner read more.

## The roster

A running computer asks for each computer it knows, one small request each, but a computer it has never heard of would be found only by listing the journal folders, which is done rarely (it costs about ten times a get). The **roster** is how a newcomer is noticed on the ordinary poll. It is a hint: a drive without one works as before, and it is created by the next publish.

**Key.** `roster/<number as 8 decimal digits, zero-padded>`, numbers from 1 with no gaps made by a writer, for example `roster/00000001`. One object per computer that has published.

**Body.** The 8 bytes `4A 44 52 4F 53 54 1A 0A` ("JDROST", then 1A and a newline), then the computer's device id (16 bytes): 24 bytes, no name and nothing else. On an encrypted drive the body is one sealed blob (purpose `Journals`, subkey 2) with the object's full key as text as the associated data, so a copy under another number does not open: 72 bytes. The id is a random value that already appears in the journal keys; no computer name is ever stored here.

**The roster is a hint, and the listing is what guarantees every computer is found.** Nothing about the roster may fail, slow, or change a publish, a poll of the known computers, a pull, or an open. Its worst outcome is that a computer is found by the next listing of the journal folders instead of by the next poll. An entry that is lost, damaged, or overwritten (an overwrite can happen on a store that ignores "only if absent", or when someone with write access to the bucket makes one) delays the discovery of that computer to the next listing. Entries are never removed, by any computer.

**Writing.** Before its first batch of a run, a computer that has not read its own id in the roster reads the entries after the last number it knows, and if it is still not named, stores its entry with a write that refuses to replace (`If-None-Match: *`) at the next number. If another computer took the number, it reads that entry and tries the next. After 16 tries it gives up for the rest of the run (at most once, so a roster it cannot join costs its requests once, not on every batch) and the listing finds it. A write the service refuses for good (access refused: a key that is not allowed to write under `roster/`) turns the roster off for the rest of the run: the batch is written as if there were no roster. Any temporary failure of the write (a lost connection, a time-out, an I/O error, the service unavailable or asking to slow down) leaves the roster on, and the join is tried again at the next publish, at most once per publish. Two computers that join at the same moment get two numbers. A computer never changes or removes an entry.

**Reading.** On every poll, pull, and open, a computer asks for the next number it has not seen (a ranged GET of at most 1,025 bytes) and goes on while entries exist, at most 256 per refresh and 4,096 in all (past that, the roster is ignored for the rest of the run and only the listing is used). A missing object ends the walk (as does Amazon's 403 for a missing key). A failed read never fails the refresh: the known computers are read as usual, and the same number is asked for again on the next poll (an entry that fails three polls in a row is skipped). An entry that is longer than 1,024 bytes, does not open, or has the wrong shape is skipped for good.

**Names on probation.** An id that only the roster names is not trusted to have a journal. It is asked for its journal along with the known computers on the poll that found it and on the next two, and counts as a new computer only when a batch of its journal has been read (so it starts a pull and resets the idle schedule only then). If no journal appears in those three asks, the name is dropped and never saved; only the listing can bring it back. A hostile or broken roster can therefore cost a bounded number of requests, and can never make a computer believe a batch: batches are read, checked, and opened exactly as before.

- The object is at least 32 bytes, the magic matches, the version is one it knows, the reserved field is 0, and the entry size is the one the version defines.
- The index offset is not past the start of the trailer, the entry count is at most 1,048,576, and the index occupies exactly the bytes between the index offset and the trailer: count times entry size equals the distance from the index offset to the trailer.
- For every entry, the length is from 1 to 4,194,304, and the piece lies inside the data area: the offset is not past the index offset, and the length is not more than the distance from the offset to the index offset. (Compute it that way, not as offset plus length, which can wrap around in 64 bits.)
- A piece read from the pack is used only if the SHA-256 of its bytes equals its fingerprint.

A reader that finds any of these wrong treats the pack as damaged and does not use it. It may still use the other packs.

**One piece in several packs.** The same fingerprint may appear in more than one pack: two computers may have stored the same piece at once, and a writer stores a piece again when every pack that claims it has failed the check above. A reader may use any location whose bytes match the fingerprint, and should keep every location it learns of rather than only the first, because an index entry is only a claim and the bytes under it may be wrong or may have decayed. A reader that finds a location whose bytes do not match notes it as bad, and does not rely on it for that piece again; a writer treats a piece whose every location is bad as not stored. A later version of this format may add per-piece data to each entry (a larger entry size) and will change the version number to say so.


## Journals

**The rule: no two computers ever write the same object.** Each computer (a "device") has a random 16-byte id, written as 32 lowercase hexadecimal digits where a name is needed, and a display name. It writes only under its own id, and it never replaces a journal object. A computer learns the state of the drive by reading every device's journal.

**Journal key.** A device's *n*-th batch (*n* starts at 1) is the object

    journal/<device id, 32 hex digits>/<n as 12 decimal digits, zero-padded>

for example `journal/00112233445566778899aabbccddeeff/000000000042`. The keys of one device sort in sequence order. Sequence 0 and numbers past 999,999,999,999 are not used. A reader lists a device's batches after the last one it has and takes them in order; **it stops at the first missing number**, because that batch has not arrived yet and the later ones wait for it.

**The clock.** Each batch carries a Lamport clock value. A device's next batch carries one more than the largest clock value in any batch it has read, its own included, so a batch always has a larger clock than every batch whose changes it knew about. The first batch of a new drive has clock 1. A reader refuses a batch whose clock is above 2^62 (4,611,686,018,427,387,904), and one whose sequence is above 2^62, so that a forged value cannot make the next clock wrap around to 0. Wall-clock time in a batch is for people (the date in a conflict name, Version History, "restore to a day"), never for deciding anything except the "state as of a time" below.

### Paths

A path is UTF-8 text, relative, with parts separated by `/`. The rules are the same on every system, because a path written by one computer is restored by all of them:

- At most 4,096 bytes in all, at most 64 parts, and at most 255 bytes in a part.
- No part is empty, `.`, or `..`.
- No character is a control character (U+0000 to U+001F, U+007F, U+0080 to U+009F). The text must be well-formed UTF-8 (no overlong forms, no surrogates, nothing above U+10FFFF).
- No part contains any of `\ : * ? " < > |`.
- No part ends in a dot or a space.
- No part is a reserved device name on Windows: CON, PRN, AUX, NUL, COM1 to COM9, or LPT1 to LPT9, compared without regard to case, with or without an extension (`aux`, `Aux.txt`, and `AUX.tar.gz` are all refused).
- No part starts with `.jd-`: the engine keeps those names for its own temporary files.

A writer and a reader both check this; a batch with a bad path is refused whole. A computer whose folder holds a name that breaks these rules does not publish it; it counts it and goes on.

### The batch

All integers are little-endian and unsigned unless said to be signed. A string is a 4-byte length followed by that many bytes. A batch is one object:

| Field | Size | Notes |
|---|---|---|
| magic | 8 | the bytes `4A 44 4A 52 4E 4C 1A 0A` ("JDJRNL", then 1A and a newline) |
| format version | 4 | 3, or 4 for a batch that carries Free records (2 is still read, as marks 0 and no replaced versions) |
| device id | 16 | must equal the id in the key |
| sequence | 8 | at least 1 and at most 2^62; must equal the number in the key |
| clock | 8 | at least 1 and at most 2^62 |
| wall-clock time | 8 | signed, milliseconds since 1970-01-01 UTC |
| device display name | string | 1 to 256 bytes, UTF-8, no control characters |
| change count | 4 | at most 100,000 (a writer writes at most 10,000 and splits longer lists across batches) |
| the changes | | one after another |
| pack count | 4 | at most 1,024 |
| pack names | 32 each | the packs this batch announces (below) |
| Free count | 4 | **version 4 only** (a version 2 or 3 batch ends after the pack names): at most 100,000 (a writer writes at most 10,000), and at most the bytes that remain divided by 6 |
| Free records | | one after another (below) |

A change starts with a 1-byte kind and the path as a string, then:

* **put** (kind 1): the base (28 bytes, below); marks (1); the number n of replaced versions (2, at most 4,096); n replaced versions (28 bytes each, written as a base; see "Heads"); file size (8); modification time (8, signed, milliseconds since 1970 UTC); flags (1: bit 0 is the executable flag, other bits 0); piece count (4); then for each piece its 32-byte fingerprint and 4-byte length. Each length is 1 to 4,194,304 and the lengths add up exactly to the file size. An empty file has size 0 and no pieces.
* **delete** (kind 2): the base (28 bytes); marks, n, and the n replaced versions, as in a put.
* **folder** (kind 3): nothing more. A folder change has no base, no marks, and no replaced versions.

The **base** names the version of a path that the writing device had in its state when it made the change: 16 bytes device id, 8 bytes sequence, 4 bytes index. "No base" is 28 zero bytes (sequence 0 with everything else 0; any other form with sequence 0 is refused). The id of a version is (device id, sequence, index), where the index is the change's position in its batch, counting from 0. A rename is a delete plus a put.

**Announcing packs.** After its changes, a batch carries the names of the packs its writer finished uploading since the batch before it (or since it began, for its first batch): the 32 bytes that follow `packs/` in each pack's key, that is, the SHA-256 of the pack. A writer writes the name of a pack down before it writes any batch that could name a piece in it, keeps the names of packs not announced yet, and puts them in its next batch, at most 1,024 in one (more wait for the batch after). A writer announces a name once, but a reader must accept a name more than once, and a name of a pack that is not there. A reader that learns of a batch learns of its packs: it reads a pack's trailer and index (the two requests of "Reading" under Packs) when it needs a piece that is in none of the packs it has read, and not otherwise. The names are a hint from a holder of the drive key and grant nothing: a piece is used only if its bytes match its fingerprint, wherever the reader found the pack. A pack that is announced and missing or damaged is handled as a damaged pack is (see Packs). A reader that needs a piece that is in no pack it has read or been told of (the batch that announced the pack is damaged, or its writer stopped before it wrote the batch) may list `packs/` and read the index of each pack it does not know, as a last step; a reader that checks the whole drive does that list too.

**Free records (version 4).** A Free record says "this computer no longer holds the bytes of this path". Each record is a 1-byte kind (only 1, Free, exists) and the path as a string (a valid path, at most 4,096 bytes). The records follow the pack names, after a 4-byte count; a version 4 batch always has the count, even if it is 0. A version 2 or 3 batch has no Free section, and a writer that has no records writes version 3, byte for byte as before. A batch may have Free records and no changes at all (its change count is 0); it still takes a sequence number and a clock value like any batch. In one batch the changes apply first, then the records. The records are not versions: no rule of the shared state (Version History, Deleted Files, restore to a day, export, conflicts) acts on them, and another computer's reader ignores them for the shared view. A path may appear more than once in a batch, in any order; a reader keeps the order written and a writer should not repeat a path. A reader refuses the batch (as damaged) when the count is over 100,000 or more than the bytes left can hold, a record is cut short, a kind is not 1, a path is not valid, or any bytes remain after the last record. A version above 4 is not read. A build that reads only versions 2 and 3 treats a version 4 batch as damaged and stops reading that computer, as for version 3 above.

**Reading a batch** a reader must check every count and length against the bytes that remain before using it, never allocate from a number it has not checked (a count of 4,294,967,295 must fail quickly), refuse a batch whose header does not match its key, and refuse one with bytes left after the last pack name (after the last Free record, for version 4), and one whose pack count is over 1,024 or more than the bytes that remain can hold. A version other than 2, 3, or 4 is not read. A version 2 batch reads as marks 0 and no replaced versions. A reader also refuses a batch (as damaged) with an n above 4,096, with n replaced versions that do not fit in the bytes that remain, with a replaced version whose sequence is 0, with the same replaced version twice in one change, or with more than 100,000 replaced versions in all its changes. The marks byte means nothing yet: no rule reads it, and a reader keeps it as written and writes it back as read (a batch is checked by encoding it again). A build that reads only version 2 treats a version 3 batch as damaged and stops reading that computer, so every computer of a drive is upgraded together; a computer must not go back to such a build after it has written version 3 batches (it would find its own journal damaged and take a new identity). A batch object is at most 128 MiB (see "Sealed journals"). A damaged batch is not used; the batches before it still are. A reader stops reading that one device's journal at the damaged batch, exactly as at a gap: the device's later batches wait, the damaged key is reported to the user, and every other device's journal is read as usual. A device whose own batch is damaged never writes that sequence number again; its next batch goes after the highest key it finds.

### What a computer keeps locally

Not part of the bucket format, so another program may keep other files, but this is what the engine keeps in its state folder to start without reading the drive's history again. All of it can be thrown away: whatever is missing or fails its check is read from the bucket, and nothing is ever used in part.

- `cache/j-<device id>-<first>-<last>`: the batches of one computer from sequence *first* to *last*, each in its plain form (as under "The batch", after any opening of a sealed blob), one after another, with a SHA-256 of the whole file at its end. Files of one computer follow on from each other from sequence 1; more than 16 of them are joined into one. A file that fails its check, or does not follow on, is removed with the later ones of that computer, and those batches are read again.
- `cache/meta`: the computers it knows, and whether a refused request for a missing key has meant "not there" in this bucket, with a SHA-256 at its end.
- `cache/packs`: every pack read so far with each piece's fingerprint, offset, and length, and the packs found damaged or missing, with a SHA-256 at its end. Lost, it is rebuilt as packs are needed.
- `unannounced`: the packs this computer has uploaded and no batch of its own has announced yet. It is written when a pack is uploaded, before any batch can name it, and a pack leaves it when a batch that names it has been written.

At a start the computer folds its cache, then asks for each known computer's next batch (one request each, answered "not there" when nothing is new) and lists the journal folders once for computers it has not heard of. Before it first writes after a start it reads its own newest cached batch again from the bucket: if that batch is missing or different, the cache and the snapshot are set aside and its own journal is read in full. So is the case when a batch of its own already stands where its next one would go. A check of the whole drive reads every journal again.

## Encryption

This section is enough to read an encrypted drive. All numbers are little-endian. All encryption is done by libsodium; nothing here is a cipher of our own. A **drive key** is 32 random bytes made once, when the drive is set up. A **drive id** is 16 random bytes that name the drive. A **key number** is a counter that starts at 1; version 1 only ever has number 1, but a reader always picks the key by the number written in the object it is reading. A **lock** is a copy of the drive key encrypted under something a person knows: a passphrase or a recovery key.

### Subkeys

The drive key is never used directly. Four subkeys come from it with `crypto_kdf_derive_from_key`, using the 8-byte context `JeffDriv` (the letters, with no end mark) and these subkey ids:

| Id | Used for |
|---|---|
| 1 | sealing pieces |
| 2 | sealing journals |
| 3 | keyed fingerprints |
| 4 | the key object's lock list tag, and nothing else |

### Sealed objects

`seal` encrypts one byte string with `crypto_aead_xchacha20poly1305_ietf`, which also detects any change. A fresh random 24-byte nonce is made for every call and is stored in the result.

| Bytes | Content |
|---|---|
| 4 | magic `JDS1` |
| 4 | key number |
| 24 | nonce |
| rest | ciphertext followed by its 16-byte tag (so a sealed empty string is 48 bytes) |

The key is the subkey whose id is the **purpose** (1 pieces, 2 journals, 4 key object). The **associated data** is authenticated but not stored; the reader rebuilds it: the 16-byte drive id, the 4-byte key number, the one-byte purpose, then the caller's own bytes (for example the object's name in the bucket). So an object copied from another drive, opened for another purpose, or renamed in the bucket fails the check. A reader tells three failures apart: not sealed (shorter than 48 bytes, or no magic), unknown key number, and failed check.

### Keyed fingerprint

On an encrypted drive a piece's fingerprint is HMAC-SHA-256 (`crypto_auth_hmacsha256`) of the piece's bytes, with subkey 3 as the key. It is 32 bytes, the same size as the plain SHA-256 fingerprint a drive without encryption uses, so names and recipes keep their shape.

### Passphrase and recovery key locks

A passphrase becomes a 32-byte **lock key** with Argon2id (`crypto_pwhash`, algorithm `ARGON2ID13`) over the passphrase's UTF-8 bytes, a 16-byte random salt, a number of passes, and an amount of memory in bytes. The defaults are 3 passes and 256 MiB. The parameters are stored in the lock, so they are input from the bucket and are not trusted: a reader refuses fewer passes than 1 or more than 8, memory under 8,192 bytes or over 1 GiB, before it calls Argon2id at all. The slow step is also bounded by what one open call may spend, whatever the bucket holds: an object with more than 2 passphrase locks is damaged (version 1 writes exactly one) and is skipped before any derivation; one open call runs Argon2id at most once for each distinct (salt, passes, memory) and at most 2 times in all, across every object it examines. An object that would need a third run is treated as damaged.

A **recovery key** is 32 random bytes. Its lock key is `crypto_kdf_derive_from_key` of it with context `JeffRcvr`, subkey id 1. It already has full strength, so it needs no slow step.

A lock's sealed drive key is `crypto_aead_xchacha20poly1305_ietf` of the 32 drive key bytes under the lock key and a random 24-byte nonce, giving 48 bytes (32 plus the 16-byte tag). Its associated data is the drive id (16), the key number (4), and the lock's type byte (1).

**Recovery key text.** The 32 bytes are written in base32 using the alphabet `123456789ABCDEFGHJKMNPQRSTUVWXYZ`: the digit 0 and the letters O, I, and L are left out because they are mistaken for each other or for 1 (the 1 stays, since I and L are gone). 256 bits take 52 characters, the last carrying 4 zero padding bits. Two more characters follow, a 10-bit check: add up each character's value (its position in the alphabet, starting at 0) times its place number (1 for the first character, 2 for the second, and so on up to 52), then take the remainder after dividing by 1021. This check catches every single wrong character and every swap of two neighbors. The 54 characters are written in groups of 4 separated by hyphens, 14 groups with the last holding 2. When reading, case, spaces, hyphens, tabs, and line ends are ignored. A key of the wrong length, with a character outside the alphabet, with nonzero padding, or with a wrong check is refused as mistyped before any lock is tried.

### The key object

One object per version of the drive's lock list, named `keys/` + a 12-digit zero-padded sequence number + `-` + 16 lowercase hex digits (8 random bytes). It is at most 64 KB and holds at most 64 locks, of which at most 2 are passphrase locks; a reader treats anything bigger as damaged. A reader examines at most the 16 objects with the highest sequence numbers in one open call.

| Bytes | Content |
|---|---|
| 4 | magic `JDKO` |
| 2 | format version, 1 |
| 1 | encryption: 0 none, 1 encrypted |
| 4 | reserved, zero (a reader refuses nonzero as made by a newer version) |
| 16 | drive id |
| 4 | key number (0 when encryption is none; any other number is damaged) |
| 2 | number of locks |
| 8 | sequence number: the same number as in the object's name |
| | the locks, each: 1 byte type, 4 bytes body length, the body |
| 32 | tag (encrypted only) |

A drive with encryption none has no locks and no tag: the object ends after the sequence number. Lock types:

- Type 1, passphrase, body 100 bytes: salt (16), passes (4), memory in bytes (8), nonce (24), sealed drive key (48).
- Type 2, recovery key, body 72 bytes: nonce (24), sealed drive key (48).
- Any other type: a reader skips it by its length and keeps it unchanged when it rewrites the object. Later versions add a lock for each person.

The **tag** is HMAC-SHA-256 with subkey 4 over every byte before it, the sequence number included. A reader refuses (as damaged, and skips) an object whose sequence number inside differs from the one in its name, so an old object copied or renamed to a higher name does not count as newer. The key to check it is the drive key, which a reader has only after one lock opens. So the order is: read the object, open one lock, check the tag. A tag that fails means the lock list was altered (a lock added, cut out, or swapped) and the object is damaged. A lock whose sealed drive key does not open means the passphrase or recovery key is wrong; the two are different errors. (A flipped bit inside the very lock being opened looks like a wrong passphrase.)

**Which object counts.** The current object is the one with the highest sequence number that parses and whose tag checks after a lock opens. A higher object that is damaged is skipped and reported, not fatal. A higher object that is intact but whose lock will not open is not skipped: the passphrase is wrong for the drive as it now stands, even if an older object would have accepted it.

Anyone who can write to the bucket can make a drive unopenable: by planting key objects that are intact but whose locks open with nothing (the newest one then counts), by planting so many higher names that the real object falls below the 16 a reader examines, or by deleting the real key object. That is the same power as deleting the data, and the format does not try to prevent it. What it does is make it plain: the app reports "the newest key object in the bucket does not open with this passphrase or recovery key", never "wrong passphrase", because a typing mistake is only one of the possible causes.

**Going back.** A device keeps the highest key object sequence number it has opened in its pin (below). If it is later handed a drive opened from a lower one, which is what happens when the newest key object is deleted so that an older one becomes current, it refuses to open, before it reads or writes anything in the bucket. A normal change of passphrase writes a higher number and moves the pin up.

**Changing the passphrase** writes a new object with the next sequence number (above every number in the bucket, damaged ones included), with a new passphrase lock and every other lock copied byte for byte, then deletes the older key objects. Nothing else in the bucket changes, and the drive key stays the same. If the program stops between the write and the delete, the new passphrase already works. The old passphrase stops being a danger only once the old object is gone: a reader always uses the newest object, but until the delete happens the old object still opens with the old passphrase for anyone who can read it directly. A new recovery key is made the same way, replacing the recovery lock.

### Sealed packs (version 2)

A pack on an encrypted drive has the same three parts as a plain pack, in the same order, and is found the same way (the last 32 bytes, then the index). Only the content differs. All integers are little-endian.

1. **The data area.** Each piece is sealed on its own (see "Sealed objects") with purpose 1 (pieces). The associated data is the piece's 32-byte keyed fingerprint (the fingerprint of the plain piece, see "Keyed fingerprint"), so a sealed piece opens only under the fingerprint it was made for. A sealed piece is its plain length plus 48 bytes. The sealed pieces follow one another with nothing between them.
2. **The sealed index.** The plain index is the same list as in version 1: one 44-byte entry per piece (32-byte keyed fingerprint, 8-byte offset, 4-byte length), where the offset and length are those of the *sealed* piece in the pack. The whole list is sealed as one blob with purpose 1 (pieces; the associated data keeps it apart from a piece). The associated data is the 8 bytes `JDPACKIX`, the 8-byte index offset (little-endian, the same number as in the trailer), and the 4-byte entry count, so an index copied onto another pack, even one with the same count, does not open. The blob is the count times 44, plus 48 bytes.
3. **The trailer.** 32 bytes, plain (not sealed), so that a reader finds the index with one request for the last 32 bytes. Same layout as version 1, with these meanings:

| Bytes | Field |
|---|---|
| 0 to 7 | index offset: where the sealed index blob starts (also the size of the data area) |
| 8 to 11 | entry count: the number of pieces, which is also the number of 44-byte entries inside the blob |
| 12 to 15 | entry size: 44, the size of an entry *inside* the blob |
| 16 to 19 | format version: 2 |
| 20 to 23 | reserved: 0 |
| 24 to 31 | magic, as in version 1 |

The sealed index blob must fill exactly the bytes between the index offset and the trailer, so the distance from the index offset to the trailer equals count times 44 plus 48. A reader checks this, and that the count is at most 1,048,576, before it asks for the index, so the request size comes from a checked number. A sealed piece's length is from 49 to 4,194,352 bytes (a piece of 1 byte to 4 MB, plus 48); the piece must lie inside the data area, as in version 1.

**A pack's key** is `packs/` plus the SHA-256 of the whole object as stored (the sealed bytes, trailer included), 64 lowercase hexadecimal digits. Anyone can check a pack against its name without the key. Two computers that seal the same pieces make different packs, because every seal uses a fresh random nonce; the bucket then holds both, and the piece is in two packs, which a reader already handles (see "One piece in several packs").

**Writing.** As in version 1, with the fingerprint keyed and the data area counted in sealed bytes: a pack is put when its data area reaches 16 MB (16,777,216 bytes) of sealed pieces or 1,048,576 pieces.

**Reading.** To open a piece a reader fetches its sealed bytes by range, opens them with purpose 1 and the keyed fingerprint as associated data, and then computes the keyed fingerprint of what came out and compares it with the fingerprint it wanted. A piece that does not open or does not match is a bad location, exactly as a plain piece that fails its hash is.

**What is authenticated.** Every sealed piece (its contents, its fingerprint, the drive, the key number, and the purpose), and the index (all entries, the count, the drive, the key number, and the purpose). The trailer is not sealed; it holds no secret, and a changed trailer is caught because the index or a piece then fails to open, or the sizes do not add up. The pack as a whole is checked only by its name (the SHA-256 of its bytes), which anyone can recompute; no key is needed for that.

**Refusals.** The two kinds are never mixed:

- On an encrypted drive, a pack whose version is 1 is damaged and is not used.
- On a plain drive, a pack whose version is 2 is damaged and is not used.
- A sealed index or piece that does not open (a flipped bit, the wrong drive, the wrong fingerprint) is damaged: for an index, the whole pack is not used and the other packs still are; for a piece, that location is bad and the next location of the piece is tried.
- A sealed index or piece made with a key number the reader does not have means the pack cannot be used by this reader. It is reported apart from damage, because a newer version of the program may hold the key.
- Every size read from the bucket (count, index length, piece length) is checked against the limits above and the size of the object before any buffer is made.
- A pack object is at most 96 MiB (the biggest a writer makes is under 64 MiB: a data area of 16 MiB plus one piece, an index of at most 1,048,576 entries, and the trailer). A reader that wants a whole pack asks for 96 MiB plus 1 byte at most; a longer pack is damaged and is never fetched whole. A trailer on an object longer than that is refused without reading the index.

**What the storage service can still see.** It cannot read file contents, names, or folder structure, and it cannot tell whether two pieces are equal across drives (fingerprints are keyed per drive). It can see how many objects there are and when each is written, how large each pack is, and, from the byte ranges a reader asks for, where one piece ends and the next begins, so every piece length to within the 48 bytes of sealing. From the pattern of writes and reads it can guess when files change and roughly how big they are. Anyone who can write to the bucket can delete or replace objects; sealing detects a changed pack or piece but cannot prevent a deletion.

### Sealed journals

On an encrypted drive each batch object is one sealed blob (see "Sealed objects"; purpose `Journals`, subkey 2) whose plain content is exactly the batch described under "The batch". The **associated data** is the object's full bucket key as text, `journal/<device id, 32 hex digits>/<12-digit sequence>`, so a batch copied to another name, another device's folder, or another sequence number does not open. A reader still checks that the device id and sequence inside the opened batch equal the ones in the name. A batch object is at most 128 MiB, sealed or not (a writer's biggest batch without long recipes is 10,000 changes with 4,096-byte paths, about 42 MB, and a writer refuses to write more than the limit). A reader asks for 128 MiB plus 1 byte at most, and a longer object is damaged exactly like any other damaged batch.

A reader refuses (the batch is *damaged*, with the same effect as any damaged batch: it stops that one device's journal and the batches after it wait; other devices go on) when:

- the drive is encrypted and the object is not sealed (a plain batch planted in the journal, whose changes are never applied);
- the drive is plain and the object is sealed;
- the object does not open (a flipped bit, another drive's key, a changed name);
- the key number in the object is not one the reader has. This is damage too, but it is reported apart ("unknown key"), because a newer version of the program may hold that key.

Sizes are checked against the limits of the batch format before any buffer is made from a number in the bytes.

**What the storage service can still see.** The device ids and sequence numbers (they are in the keys), how many batches each device has and when each was written, and the size of each batch to within the 48 bytes of sealing, which tells roughly how many changes it holds. It cannot see paths, file names, device display names, recipes, or modification times.

**The pin.** A computer's own protection against a downgrade is not part of the bucket format. At its first open a device writes a small file, `pin`, in its state folder with the drive id (or just "plain"), whether the drive is encrypted, and for an encrypted drive the highest key object sequence number it has opened ("sequence N"; a pin without that line counts as 0, and the line is added at the next open). At every later open it compares that with what it was handed, and refuses to open, before it reads or writes anything in the bucket or the folder, if the pin says encrypted and it is given no keys or the keys of another drive, or if the pin says plain and it is given keys. A state folder made before pins existed is taken to be a plain drive. A pin that exists but cannot be read or understood is a refusal, never a reason to write a new one. For the same reason, a secret never opens a key object that says "encryption: none" (that is a distinct "not encrypted" answer); a plain drive is opened only by an explicit call.

## Putting journals together

The state of the drive is a pure function of the **set** of batches read: two computers that have read the same batches get the same state, whatever order they read them in. Nothing is written to settle a conflict. A batch read twice counts once.

**Order of versions.** Versions are ordered by (clock of their batch, device id compared as 16 bytes, sequence, index). Everything below that says "earliest" or "latest" means this order.

**Which bases count.** A base counts only if the version it names has been read **and** sorts before the version that names it. A base that names a version not read yet counts for nothing for now; when that batch arrives, the state is exactly what it would have been had it been there from the start. (The second condition costs an honest device nothing, since it wrote the base after reading it, and it makes a crafted loop of bases harmless.) A base may name a version of a different path; that is how a conflict copy is kept or deleted (below).

**Which references count.** A put or delete refers to other versions by its base and by its replaced versions. A base **counts** if the version it names has been read and sorts before the owner (by clock, then device id, then sequence, then index); it may be at another path (a keep). A replaced version **counts** if it has been read, is at the owner's path, and sorts before the owner by the same full key. One that does not count now (unread, at another path, or sorting after the owner or equal to it, which includes the owner itself) counts for nothing, and counts later if it is read later. Duplicate ids, and ids of the owner's own batch, are accepted and follow these rules. A replaced version never gives its owner a base.

**Heads.** A put or delete version is *superseded* if any version that counts names it as its base or among its replaced versions. The put and delete versions of a path that are not superseded are its **heads**. Folder changes are never heads and never superseded. A copy head that a writer could not name is treated as a copy, not as hidden: a put may name it only below its base's key, and a delete never names it.

**What a writer names.** A put or delete names among its replaced versions only put heads whose bytes (same size, same pieces in the same order) equal those of its own base, and which are *hidden* (neither the file at the path nor a conflict copy: dropped by rule 1 below, or beaten by an earlier head with the same content) or, for a put only, have a key below its base's. A delete never names the file at the path or a conflict copy: key order does not say what its writer had read. A change with no base names nothing, and so does a change whose base is at another path (a keep). A put with no base, at a path where the state has no file and has a delete head, takes the delete head with the lowest key as its base (a restore, or a file made again); it names nothing. One change names at most 4,096 versions (the lowest keys), and one batch carries at most 100,000. A writer chooses every name of a publish from the state it read, before it writes the first batch of that publish.

**The state of a file path.**

1. Take the heads that are puts. Drop every put head that has the same content (same size and the same pieces in the same order; the modification time and flag do not matter) and the same base as a superseded put at the same path (no base on both counts as the same base): it is the same edit made twice (two computers that started with the same file, or made the same change), and the path has moved on from it. Also, if no delete version exists at the path (superseded or not), drop every put head that has no base that counts and has the same content as any superseded put at the same path: a put with no base says "I found this file and know nothing of its past", so when its bytes are those of a version the drive has already moved on from, it is a stale copy of that version, not a new edit, and it must not outrank what replaced it. For example, a computer publishes a file as version V, loses its records, takes a new identity, and publishes the same bytes again with no base; another computer then edits V into P. The new put is dropped, and P keeps the name instead of becoming a conflict copy of a file that nobody edited at the same time. Or an unrelated computer happens to create the same old bytes at that path: it is treated as holding the old version, and it receives the current one. The bytes of a dropped put stay in the path's history. With a delete at the path (superseded or not) this second rule does not apply, because a restore of a deleted file, or someone making it again, looks the same; so a stale copy can still bring back a deleted file. The rule also does not help when the later edit was made from the stale copy itself, or when the stale copy has a base: both heads are kept, the earlier one keeps the name, and the other is a conflict copy. If this would drop every put head, drop none. Of the heads left with the same content, keep only the earliest. A delete never beats a put: if any put head remains, every delete head is ignored. (If no put head remains, the path has no file.) Delete heads never show, so the rule needs no word for them. The rule looks only at which versions are superseded and at the bases, which depend on the set of batches and on nothing else, so the order of reading cannot change the result.
2. The earliest remaining put head keeps the path. Each other one is a **conflict copy**.

**Conflict copies** are files in the state, marked as copies, each recording the version it is and the path it was a head of. Their name is the original path with the last part changed: split the last part into stem and extension (the extension is from the last `.` to the end, unless that dot is the first character of the part or the last character of the path, in which case there is no extension), and write

    <directories>/<stem> (changed on <device name>, <YYYY-MM-DD>)<extension>

where the device name is the display name in the copy's batch with each of `/ \ : * ? " < > |` replaced by `_`, and then cut to at most 64 bytes (at a character boundary, never inside a UTF-8 character), and the date is the UTC date of that batch's wall-clock time. A year outside 0001 to 9999 has no four-digit form: the date is then written as the nearest limit, `0001-01-01` or `9999-12-31`. If that name is taken, write ` 2`, then ` 3`, and so on after the closing parenthesis and before the extension, until it is free.

**Names that would be too long.** The name must still be a path (see Paths). If its last part would pass 255 bytes, or the whole path 4,096, take bytes off the end of the stem (the part before the extension), at a character boundary, until it fits; the ` 2`, ` 3` numbers count toward the length, so a numbered name is cut as far as it needs. The directories and the extension are never changed. If the name does not fit even with an empty stem (the directories alone, or the extension, leave no room), the copy is left out of the state, and the state counts it in "copies that could not be named". The same rule gives the name of an entry moved aside by a folder (below). Every computer cuts the same way, so every computer names the same copies. A name is taken if a path has a file in the state (not a copy), or an earlier copy has it. Copies are named in the order of their versions, after every real path is settled, so every computer gives the same names.

A computer that keeps a conflict copy writes a put at the copy's path with the base set to the copy's version; one that deletes it writes a delete at the copy's path with that base. Either makes the version at the original path superseded, and the conflict is over. Until someone does one of these, the other head stays a head, so an edit of the winner alone makes a new conflict, and the older head, which has the earlier clock, takes the path back.

**When the user changes the original path.** A computer whose user edits or deletes the file at a path that has conflict copies writes the keeps first, in the same batch as the edit or delete: for each copy, a put at the copy's path with the copy's own contents and the base set to the copy's version. (A copy whose own path the user changed in the same round is left out: that change settles it.) After an edit, the original path holds the edit and each copy is an ordinary file at its conflict name. After a delete, the original path has no file and each copy is still an ordinary file at its conflict name; without the keeps, the losing version would be the only put head left, would take the original path back, and the copy would vanish.

**A file under a file's name.** A name cannot be a file on one computer and a folder on another, so after the conflict copies above are named, the state is adjusted once more. An entry (a file or a conflict copy) at path P is **shadowed** if any other entry lies under `P/` (its path starts with P and a `/`). Only entries count: a folder record never shadows a file, and a folder record at P, or at any path below P, is ignored while an entry holds the name P (see Folders). Take every shadowed entry out of the state, then put each back, in the order of its version, at the conflict name worked out from its present path P exactly as for a conflict copy (`<directories>/<stem> (changed on <device name>, <date>)<extension>`, with the device name and date of the batch of that version), marked as a copy of that version. Its `conflictOf` is P (an entry that already was a copy keeps its own). A name is taken here if it is a file in the state or if any entry lies under it; the ` 2`, ` 3` rule is the same. Shadowing is found from the state before this step, so a file `a`, a file `a/b`, and a file `a/b/c` give copies for both `a` and `a/b`, in the folder that holds them. P is then a folder. If the entries under P go away, the file is not shadowed any more and returns to P. Nothing else changes: an untouched copy is never journaled, and a computer that edits, deletes, or renames the copy writes a put or delete at the copy's path with the base set to the copy's version, which supersedes the version at P for good.

**Folders.** A path has an explicit folder record if, among its folder changes and its delete changes (all of them, superseded or not), the latest is a folder change. The folders of the state are the explicit records (leaving out any at or below the name of an entry), every folder that contains a file of the state (copies included), and the parents of all of these, at every level up to the top (a record for `a/b/c` makes `a` and `a/b` exist too). A delete of a folder path therefore removes only the explicit record; the files inside go away by their own deletes.

**State as of a time.** The same computation using only the batches whose wall-clock time is at or before the moment. (A batch with a skewed clock is simply in or out; versions that name a base outside the set count as having no base.)

**History of a path** is every version (put, delete, and folder) written for the path, in version order, with the device name and wall-clock time of its batch.

## Checkpoints

A computer that joins a drive, or has lost its state folder, would read every batch of every computer once: on an old drive, tens of thousands of requests. A **checkpoint** is one object that holds the batches of every computer up to a stated one, so a joiner reads that object and only the batches after it. It holds nothing the journals do not: **the state of a drive is a function of the set of batches** (see "Putting journals together"), so a checkpoint is simply that set, up to a position in each journal, in one object. Every version, superseded one, history entry, pack announcement, clock value, and display name is in the batches, so folding the batches after the checkpoint on top of it gives exactly the state that folding every batch would. A checkpoint is a cache: it is never trusted over what a computer has itself, and one that fails any check is skipped, never an error.

**Key.** `checkpoint/<total as 12 decimal digits, zero-padded>-<writer's device id, 32 lowercase hex digits>`, for example `checkpoint/000000001900-00112233445566778899aabbccddeeff`. The total is the sum of the positions in the object (at least 1), so a plain sort of the names puts the most complete one last. It is written with an exclusive create (`putIfAbsent`); two computers writing at once write different names. A name that is not exactly this form is ignored.

**Body.** Integers are little-endian and unsigned, as under "The batch".

| Field | Size | Notes |
|---|---|---|
| magic | 8 | the bytes `4A 44 43 4B 50 54 1A 0A` ("JDCKPT", then 1A and a newline) |
| format version | 4 | 1. Any other version: the checkpoint is skipped |
| computer count | 4 | 1 to 65,536, and at most the bytes that remain divided by 24 |
| positions | 24 each | for each computer: device id (16), then its position (8): the sequence of the last batch of that computer the object holds, 1 to 999,999,999,999. Computers are in ascending order of device id (compared as 16 bytes), each at most once |
| batches | | for each computer in the order listed, its batches 1 to its position in sequence order, each as a 4-byte length and then the batch exactly as under "The batch" (plain: never sealed inside, even on an encrypted drive). The device id and sequence inside must be the ones in the position list |
| digest | 32 | SHA-256 of every byte of the body above |
| signature | 4 + n | a 4-byte length n (at most 65,536) and n bytes. Version 1 writers write n = 0. It is room for a later version in which several people share a drive: a reader of this version skips the field and does not check it |

Nothing may follow the signature. The positions must add up to the total in the key. A checkpoint holds at most 4,000,000 changes in all (a Free record counts as one change), and the whole object is at most 128 MiB sealed or not, as for a batch (a writer that would pass either does not write one, and counts that).

**Sealing.** On an encrypted drive the body is one sealed blob (see "Sealed objects"; purpose `Journals`, subkey 2) with the object's full bucket key as text as the associated data, so a checkpoint copied to another name does not open. A plain drive's checkpoint is the body itself. As for batches and packs, the wrong kind for the drive is refused: an unsealed object on an encrypted drive, and a sealed one on a plain drive (it does not start with the magic).

**Writing.** After a publish or a pull, a computer writes a checkpoint of everything it has read (each computer's batches 1 to the last it has read; a computer that has a gap is not written) when at least 500 batches, summed over computers, have been read since the newest checkpoint it knows of (the one it loaded or wrote, or the highest name in the one list it makes just before it would write), and it has not written one in the last 24 hours. Both numbers are options of the engine (`checkpointEveryBatches`, `checkpointEveryMs`) that tests lower. The time of the last write is kept in the state folder (`checkpoint-time`). After a write, the computer lists `checkpoint/` and deletes its own checkpoints other than its newest two; it never deletes another computer's.

**Reading.** A computer with no journals of its own (no local journal cache, and none of its own batches in its snapshot) does one list of `checkpoint/` and looks at the four highest names that are exactly in the form above, highest first. For each: get it (at most 128 MiB plus one byte is asked for; a longer one is damaged); open it, check the key, the magic, the version, the counts against the bytes that remain before any allocation, the lengths of the batches, every batch (it must decode, with its own device id and sequence), the digest, the positions against the name, and that nothing follows; then, for each computer in the list, **read the batch at its position from the journal and require it to be byte for byte the one in the checkpoint**. That last check is what refuses a checkpoint that is ahead of the journals (a bucket restored from an older copy) or of another drive's history. The first checkpoint that passes everything is folded in; the computer then reads each listed computer's batches after its position, a computer not in the list from its first batch, and lists the journal folders for computers it does not know, as at any start. A checkpoint that fails any check is skipped; if none of the four passes, the journals are read in full. A computer that has journals of its own never reads a checkpoint. A check of the whole drive (`verify`) reads every journal and compares the newest checkpoint with what it read, and reports a mismatch.

**What a checkpoint does not do.** A reader that holds the drive key trusts it as far as it trusts the journals; there is no signature yet. A checkpoint cannot hide a batch from a joiner: the joiner still lists the journal folders and reads every batch after each position. A checkpoint that omits a computer, or stops before a computer's later batches, only makes the joiner read more.

## The roster

A running computer asks for each computer it knows, one small request each, but a computer it has never heard of would be found only by listing the journal folders, which is done rarely (it costs about ten times a get). The **roster** is how a newcomer is noticed on the ordinary poll. It is a hint: a drive without one works as before, and it is created by the next publish.

**Key.** `roster/<number as 8 decimal digits, zero-padded>`, numbers from 1 with no gaps made by a writer, for example `roster/00000001`. One object per computer that has published.

**Body.** The 8 bytes `4A 44 52 4F 53 54 1A 0A` ("JDROST", then 1A and a newline), then the computer's device id (16 bytes): 24 bytes, no name and nothing else. On an encrypted drive the body is one sealed blob (purpose `Journals`, subkey 2) with the object's full key as text as the associated data, so a copy under another number does not open: 72 bytes. The id is a random value that already appears in the journal keys; no computer name is ever stored here.

**Writing.** Before its first batch of a run, a computer that has not read its own id in the roster reads the entries after the last number it knows, and if it is still not named, stores its entry with a write that refuses to replace (`If-None-Match: *`) at the next number. If another computer took the number, it reads that entry and tries the next. After 16 tries it gives up for the rest of the run (at most once, so a roster it cannot join costs its requests once, not on every batch) and the listing finds it. A write the service refuses for good (access refused: a key that is not allowed to write under `roster/`) turns the roster off for the rest of the run: the batch is written as if there were no roster. Any temporary failure of the write (a lost connection, a time-out, an I/O error, the service unavailable or asking to slow down) leaves the roster on, and the join is tried again at the next publish, at most once per publish. Two computers that join at the same moment get two numbers. A computer never changes or removes an entry.

**Reading.** On every poll, pull, and open, a computer asks for the next number it has not seen (a ranged GET of at most 1,025 bytes) and goes on while entries exist, at most 256 per refresh. A missing object ends the walk (as does Amazon's 403 for a missing key). An entry that is longer than 1,024 bytes, does not open, or has the wrong shape is skipped for good. Each id read that this computer did not know is added to the computers it asks about, as if a list had found it. An entry for a computer that has no journal costs that computer's one request per poll and nothing else. A hostile or broken roster can only make a computer ask about more computers, never believe a batch: batches are read, checked, and opened exactly as before.

## The retention policy

How long old versions and deleted files are kept is a setting of the whole drive, stored in the bucket. Nothing removes anything yet; the setting is read by History ("Kept until") and by the cleanup that is to come.

**Key.** `policy/<computer id as 32 hex digits>/<number as 8 decimal digits, zero-padded>`, numbers from 1 in each computer's own row. A computer writes its next number with a write that refuses to replace; no object is ever replaced or removed.

**Body.** The 8 bytes `4A 44 50 4F 4C 43 1A 0A` ("JDPOLC", then 1A and a newline), the version (1), a flags byte (bit 0: initial; no other bit is used), the setting in days as 8 bytes little-endian (all ones is Forever; zero, and anything above 36,500 other than Forever, is damaged), and the service's time when it was written as 8 bytes little-endian signed seconds since 1970 (from 2020-01-01 up to, not including, 2200-01-01; anything else is damaged): 26 bytes. The time is the service's own (the Date header of its reply), never the computer's clock. On an encrypted drive the body is one sealed object (the Journals purpose) bound to its key. A reader never multiplies days by 86,400 itself: one conversion saturates.

**Order.** A policy is ordered by the service's LastModified of its object; the recorded time is used only where the store lists none. A writer reads every policy first, so its new one is ordered after all it saw: where the store lists no times it records max(the service's time, the newest seen + 1 second); where it does, a write while the service's time is before the newest policy's is refused (nothing is written), because the service's own ordering cannot be moved. Equal times: of each computer's last policy at that time, the one with the LONGER setting wins (never the computer's id); of one computer's own, the higher number.

**Setting in force.** The newest policy by that order, among the policies that are not in the future; a drive with no policy keeps everything (Forever). A policy marked initial, written by the setup for a new drive (30 days), also holds for the time before it. A policy later than the service's time plus an hour is in the future: it is not the newest and not in force until the time reaches it, and meanwhile it can only lengthen the effective retention, never shorten it (computers' clocks, a service clock that jumped). A key under `policy/` that has no policy's shape is skipped and counted; a policy that cannot be read (damaged, sealed with another key, out of bounds) makes the effective retention Forever until it can be.

**Effective retention.** The longest setting in force at any moment of the last 7 days of service time. A longer setting therefore takes effect at once and a shorter one 7 days after it was chosen. The app shows the day a shorter setting takes effect (counted from the service's time) and an Undo. Undo writes, as a new policy, the longest setting in force at any moment of the 7 days before the pending change was chosen (365, then 30, then 7: Undo gives 365, not 30); it names the newest policy the person saw and is refused when another one is the newest ("The setting was changed on another computer."), and after it nothing is left to undo. A change is made against the setting the person saw; if the drive's setting is another one by then it is refused.

## The cleanup plan

Nothing removes anything yet. This section, "Intents" and "Holds" are what the plan of the cleanup of old versions reads and decides; a later change adds the one step that acts on it. The plan is a pure function of what was read (engine/cleanplan.h) and gives either a refusal with its reason, or a **plan** with its proof: every computer's last batch number read, the number the next intent would take (this computer's highest + 1), the service's time and this computer's own, the effective retention, and for each pack the LastModified and size seen.

**Live.** A piece is live when a readable batch names it in a version that is (1) a head of any path (a put or delete no counted version supersedes: visible, conflict copy, kept copy, hidden, dropped; heads never expire), or (2) not old, or (3) named by a restore or export hold that is fresh. A version that was replaced is old only when EVERY counted version that replaced it was replaced more than the effective retention plus 7 days ago, by the service's LastModified of the journal object that holds the replacing version; a replacement whose object has no LastModified is young. "Counted" is the rule of "Which references count" above. The setting Forever keeps every version. A hold not renewed for 24 hours of service time is stale and ignored.

**What a plan may take.** A pack with no live piece at all (a pack with one live piece is never in it; copies are not counted) whose index was read, that a readable batch announced (a pack no batch names stays for ever), that no put in progress named in this computer's `state/gc-pending`, that has a LastModified, and that is not one of the newest 20 packs by LastModified (of equal times the larger key is newer). A pack whose index cannot be read is never planned. One sweep takes at most 20 % of the drive's pack bytes and at most 50 GB; more is refused and shown.

**What it refuses.** A damaged batch or one of a version this build does not read, a gap, a key number the drive does not have, a journal that could not be read (the cleanup is then *paused* for the whole drive, and says which computer and since when, until that computer is retired: `retired/`), unreadable `policy/`, `gc/` or `roster/`, a service time that is missing, more than an hour from this computer's clock, earlier than any LastModified listed, or earlier than the newest intent, a computer that is not stamped, a bucket whose list-after-write consistency has not been shown, a fresh hold that cannot be decoded, a retired computer that wrote again, and a sweep over the cap.

**The wait.** After an intent, the packs may be taken only when 7 days have passed on BOTH the service's time and this computer's own clock since the intent was written, with a fresh plan that holds the same packs (same LastModified), made under a retention no longer than the intent's (a retention that grew voids the intent). A service clock that jumps forward alone, or this computer's, therefore cannot cut the wait.

**The figures.** "Can be freed now" is the bytes of the packs a plan may take. "Held by pieces still in use" is the bytes of old pieces inside packs that still hold a live piece. Packs with no live piece that a plan does not take yet (too new, not announced, pending) are counted apart. They are known only when every computer's records could be read.

## Intents

An intent says which packs a cleanup means to move to `trash/`. A computer that is about to name a piece of an existing pack in a batch reads the intents first, and stores the piece again when its pack is named (engine/gcguard.h).

**Key.** `gc/intent/<computer id as 32 hex digits>-<number as 8 decimal digits, zero-padded>`, numbers from 1 in each computer's own row. Each is a new object under a name no other computer uses; none is replaced.

**Body.** The 8 bytes `4A 44 49 4E 54 4E 1A 0A` ("JDINTN", then 1A and a newline), the version (1), the service's time when it was written (8 bytes, little-endian, signed seconds since 1970), the writing computer's own clock then (8 bytes, the same), the number of packs (4 bytes), each pack as the 32 bytes of its name (the hex behind `packs/`), the number of proofs (4 bytes), and each proof as 8 bytes: the number of the batch of one computer's journal that the plan was proved against. At most 100,000 packs and 1,024 proofs; more, a length that does not match the bytes, an unknown version, or anything cut short is damaged. On an encrypted drive the body is one sealed object (the Journals purpose) bound to its full key as text, so an intent copied to another name does not open. An intent that cannot be read may name any pack: a reader that must not guess treats every pack as named.

## Holds

A restore to a day, a restore of a deleted folder, and an export write a hold while they read, so that a cleanup does not take the pieces they are about to read.

**Key.** `gc/hold/<computer id as 32 hex digits>-<number as 8 decimal digits, zero-padded>`, numbers from 1. A hold that names more than 1,000,000 versions is written as several objects with consecutive numbers.

**Body.** The 8 bytes `4A 44 48 4F 4C 44 1A 0A` ("JDHOLD", then 1A and a newline), the version (1), the service's time when it was written (8 bytes, little-endian, signed), the number of versions (4 bytes), and each version as the 16 bytes of its computer's id, its batch sequence (8 bytes), and its change index (4 bytes): the same identity a batch gives a version. A count above 1,000,000, a length that does not match the bytes, an unknown version, or anything cut short is damaged. On an encrypted drive the body is one sealed object (the Journals purpose) bound to its full key as text.

**Life of a hold.** It is written before the first piece is read, and names every version the run will read. It is renewed at least every hour by writing the same key again (the service's LastModified moves; no new key is made). It is removed when the run ends, whatever the outcome; a run that is killed leaves it to go stale. A run looks that its hold is still there before each batch of 64 files; when it is not, the restore stops and reports the files of that batch as missing pieces, and the export stops and says why. An export made from the bucket alone, which writes nothing, holds nothing. A computer that has seen no retention policy shorter than Forever writes no hold and asks for none.

**What a cleanup does with it.** A hold whose LastModified is more than 24 hours older than the service's time is stale and is not read. A fresh hold is read: the versions it names are live, and so are their pieces (see "The cleanup plan"). A fresh hold that cannot be read (damaged, sealed for another key or drive, or under a key of no hold's shape) may name anything, so the plan is refused until it is removed or goes stale; a hold listed and gone before it was read is skipped.

## Shared copies

A share link is a whole, readable copy of one file, kept apart from the drive. It is not encrypted, even on an encrypted drive, and it is not a piece of the drive's data: nothing in the packs or the journals refers to it.

**Key.** `shared/<expiry>-<random>/<file name>`. The expiry is 10 decimal digits, zero-padded: the Unix second after which the link stops working, by the service's clock (this computer's clock plus the difference it measured). The random part is 32 lowercase hexadecimal characters from the cryptographic random source, so no two copies share a name. The file name is the file's own name, so a browser saves the download under the right name. A name is 1 to 255 bytes of well-formed UTF-8 with no `/`, no NUL or other control byte (the C1 controls U+0080 to U+009F included), none of the characters that change the direction of text (U+200E, U+200F, U+202A to U+202E, U+2066 to U+2069), and is not `.` or `..`. A link lasts at most 7 days.

**The two clocks.** A computer trusts the service's clock only when it is within 15 minutes of its own. If the two differ by more, it makes no new share and no new link, and removes nothing.

**Link.** A link is signed as of the same service time the key's expiry was made from, for the time from then to the expiry, so it ends exactly at the key's expiry whatever this computer's clock says. If the upload ends after the expiry, the copy is removed and no link is given.

**Body.** The file's bytes as they were on the disk, nothing added. A file of up to 5 MiB is sent in one request; a larger one is sent in parts, like any large object, and the copy exists only when the last part is joined.

**No other record.** The folder where the file lives on the drive is never stored. Listing `shared/` is the list of shares, from any computer. A link is never stored either: a computer makes a new one from the key, good for the time that remains.

**Reading the list.** Keys in the bucket may have been written by anyone, so a key is used only when it matches the layout exactly (digit count, lowercase hexadecimal, one name with no `/`). Any other key under `shared/` is skipped and left alone. A reader looks at a bounded number of keys per call.

**After a failure.** If a share fails part way (the file changed while it was being sent, the service refused a part, the program was stopped), the computer tries to remove the object and to abort the unfinished upload. That is best effort: a copy it could not remove stays listed, so it can be stopped, and the sweep takes it after its expiry.

**Sweeping.** Stopping a share removes its object. A share that nobody stopped is removed by a sweep once its expiry is more than 1 hour in the past by both this computer's clock and the service's, so a link that could still work is never removed early. The same sweep aborts unfinished uploads under `shared/` whose key's expiry is that old. The keys sort by expiry, so a sweep walks from the oldest and stops at the first share that must stay. It removes a bounded number of objects and looks at a bounded number of keys per call, and hands back a place to go on from, so keys that are not shares cannot hold it up for good. A removal the service refuses is counted and the sweep goes on.

## What a reader does about a recipe that is too big for the disk

A put names a file by its pieces, and a piece may be named many times in one recipe (a large file of zeros is one stored piece repeated), so a small journal object can describe a very large file. A reader cannot refuse repeats. Before it restores a group of files it adds up their sizes and compares them with the room on the disk that holds the folder. A file that would leave less than a reserve free is not fetched in that round, and is counted. The reserve is the larger of 1 GB (1,073,741,824 bytes) or 5% of the size of the disk. When the room grows, a later round fetches it. The size a put states must always equal the sum of its piece lengths; a batch where it does not is refused whole.

## The folder policy and the freed-files index (online-only files)

Two files that belong to one computer and are never written to the bucket. They are read only by a computer for which the online-only feature has been started (`Device::oo()`); a computer that never used it has neither, and its pin file says `JDPIN 1`.

### The pin and the switch

The pin file's first line is `JDPIN 1` or `JDPIN 2`. A computer raises it to `JDPIN 2` the first time it uses the feature, and never lowers it; a program that does not know pin 2 refuses to open the state folder. The feature is on (`oo()`) if any one of these is true, so that losing one file cannot turn it off:

1. the pin says 2;
2. `state/policy` exists, even if it is damaged;
3. a batch of this computer's own id, or of an id it has given up (`state/retired`), that holds Free records (journal version 4) was read, from the bucket, the journal cache, or a checkpoint;
4. `.jd-freed/index.<id8>` exists in the data folder for this computer's id or a retired one.

When one of them is true and the pin says 1, the next open raises the pin. A computer whose pin says 2 and whose `state/policy` is missing or fails its check has **lost its policy**: it must not remove, queue, or download anything as "not kept" until the person answers the setup question again, and the answer writes `state/policy`. Files already on the disk keep syncing.

### `state/policy`

```
JDPOLICY 1
default keep            (or: default off)
keep Documents          (a rule line: `keep` or `off`, one space, a folder path)
off Photos/2026/raw
sha256 <64 lowercase hex digits>
```

A folder path is a journal path (see "Paths") with no `/` at either end. Rule lines are sorted by byte order of the folder and each folder appears once, at most 10,000 of them. The last line holds the SHA-256 of every byte before it, and the file ends with that line's newline; a file with any other shape, a wrong checksum, or a byte after the last newline is not a policy. The rule of a path is that of the longest rule folder that is the path's own folder or one above it, cut at a `/` (so `Documents` does not cover `Documents2`); with none, the default. A file is covered by the folders above it; a folder is also covered by a rule of its own. The file is written whole (to a temporary name, flushed, renamed). The first time the feature is used, the policy is written first and the pin is raised second.

### What a pull does with the policy

Only while `oo()` is true. For each file of the drive that has a different version from this computer's record (or none): a file this computer has a record of is brought as always, so a file that is still on the disk in a folder that is turned off stays current; a file it has no record of is brought only if its folder is kept by the policy, or it is a conflict copy this computer's own id made of the person's own edit. Otherwise it is **online-only**: nothing is read from the disk for it, none of its pieces is asked for (the estimates of which packs to read whole count only the files that are brought), and the pull counts it in `onlineOnly`. A name on the Leave Out list is counted as left out, not as online-only. With the policy lost, every file with no record is held back and counted in `policyHeld`. `Device::onlineList(folder, limit)` lists the online-only files (path, size, time, flag) from memory: drive files with no record, folder off, not left out; with the policy lost, every drive file with no record.

### `.jd-freed/index.<id8>`

The reserved folder `.jd-freed` is in the synced folder, and its name begins with `.jd-`, so no scan, pull, or watcher treats it as a file of the drive. Inside it, `index.<id8>` (the first 8 hex digits of the computer's id) is the record of what this computer freed, placed, and kept. It is in the data folder, not the state folder, so that restoring the state folder from a backup cannot rewind it.

It is text and append-only. The first line is `JDSPARE 1`. Every other line is one record, fields separated by a tab, and the last field is the CRC-32 (the usual one, polynomial 0xEDB88320) of every byte of the line before the tab that precedes it, in 8 lowercase hex digits:

| Kind | Fields (after the kind) | Meaning |
|---|---|---|
| `F` | atMs, path, version, spare, recipeKey | a file about to be freed, with the name of its planned spare; flushed before the Free batch is written |
| `H` | atMs, path, version, size, mtimeMs | a file a pull or hydrate may be about to place; flushed before the first rename of its group |
| `M` | atMs, path, spare, size, mtimeMs, changeNs, inode, recipeKey | the file was moved to the spare |
| `C` | atMs, path | cancelled: the path was planned or placed no more (a pull or hydrate writes it for an `H` path of its group that took no name) |
| `D` | atMs, path, spare | the spare was removed, or rescued |
| `R` | atMs, id8, path | a rescued copy of a spare, at this path |

`atMs` is milliseconds since 1970. A version is `<32 hex digits of the device id>.<sequence>.<index>`; a recipeKey is 64 lowercase hex digits; a spare is a name inside `.jd-freed` (no `/`, no control character, at most 255 bytes); a path is a journal path. A reader skips a complete line that fails its checksum or its shape and counts it; a last line that is cut short (no newline) is a torn line: it is ignored, and the next append cuts it off before it writes. A file that is empty, or only the start of the head, is a first write that was cut off: it holds nothing and is written again with its head. A whole last line with a wrong checksum is damage, not a torn line: it is never cut, and appends refuse until a person looks at the file (it may be the newest record). A file whose first line is not the head is not an index and is never replaced.

While the feature is on for this computer (it has a folder policy or a reserved folder), a pull or hydrate writes the `H` lines of a group (one per path with a file to place, one flush for all) before the first rename of that group, in addition to `state/placing`, which it writes as before. The `H` size and mtimeMs are those the placed file will have. After the group, each `H` path that took no name (it waited, a name clashed, or a program held it) gets a `C` line in one flush. A file that is not cancelled and not found with those facts at the next start is judged by its facts: if it is there with that size and mtime, its record is rebuilt (unverified, so it is read again and compared); otherwise the scan decides. The newest line of a path being `H` or `C` is how the start-up reconcile knows a path came back and was not freed. With the feature off, no `H` or `C` line is written.

The file is never deleted, not when it holds nothing and not by a compaction, because the start-up reconcile reads old lines to tell a freed file from a deleted one. A compaction (not built yet) may drop a path's lines only 30 days after they all became dead, and keeps every dead `F`, `M`, and `D` line until then. Appends are flushed (file, and the folder when the file is new) before they return.

The reader and each append read the whole file, and a file over 64 MiB is not read at all (appends to it fail); until a compaction (S6) is built, freeing more files than that allows (about 400,000 lines) is blocked, so the compaction must land before freeing can reach it.
