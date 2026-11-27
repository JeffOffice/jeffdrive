# JeffDrive format

This note says exactly how JeffDrive lays out what it stores, so that another program can read or write the same drive. It grows as the engine is built. So far it covers cutting files into pieces, naming them, and packing them into objects. Journals and encryption are not written down yet.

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

This is the fingerprint of a drive with encryption turned off. A drive with encryption on will use a keyed fingerprint instead, described here when encryption is built.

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

**Reading.** To find a piece, a reader needs the pack's index, and gets it with two byte-range requests, without downloading the pack: first the last 32 bytes (a request for the last 32 bytes also tells the object's total size), then the index. A reader must check everything it reads before using it, since a pack comes from a bucket and may be damaged:

- The object is at least 32 bytes, the magic matches, the version is one it knows, the reserved field is 0, and the entry size is the one the version defines.
- The index offset is not past the start of the trailer, the entry count is at most 1,048,576, and the index occupies exactly the bytes between the index offset and the trailer: count times entry size equals the distance from the index offset to the trailer.
- For every entry, the length is from 1 to 4,194,304, and the piece lies inside the data area: the offset is not past the index offset, and the length is not more than the distance from the offset to the index offset. (Compute it that way, not as offset plus length, which can wrap around in 64 bits.)
- A piece read from the pack is used only if the SHA-256 of its bytes equals its fingerprint.

A reader that finds any of these wrong treats the pack as damaged and does not use it. It may still use the other packs. A later version of this format may add per-piece data to each entry (a larger entry size) and will change the version number to say so.
