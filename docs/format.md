# JeffDrive format

This note says exactly how JeffDrive lays out what it stores, so that another program can read or write the same drive. It grows as the engine is built. So far it covers cutting files into pieces and naming them. Packs, journals, and encryption are not written down yet.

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
