# How JeffDrive uses cryptography

This page says what protects your files, what protects the connection to your storage service, and what does not. It is meant to be read by anyone. Each technical word is explained where it first appears.

## The short version

- When encryption is on for the drive, your files are encrypted on your computer before they leave it, with methods that a future quantum computer is not expected to break.
- The connection to the storage service is also encrypted. JeffDrive sets no preference of its own for how: your system's TLS library and the storage service agree on it, and the Drives tab shows what they agreed.
- Releases are not yet signed with a post-quantum scheme. We plan to adopt one when the tools are mature.

## What protects your files

**Encryption** turns readable data into bytes that look random, which only someone with the key can turn back. On a drive with encryption turned on, JeffDrive does this before anything is uploaded. The details are in [the design](design.md#encryption). In short:

- Setup makes one random **drive key**. On an encrypted drive, every piece of every file, and every entry in the drive's journal (the log of what changed), is encrypted with it.
- The method is XChaCha20-Poly1305. It uses a 256-bit key (a number with 256 binary digits, so there are 2^256 possible keys). It also detects any change to the data, so a damaged or tampered piece is noticed and refused instead of being used.
- The drive key is stored in the bucket, locked twice: once by your passphrase and once by your recovery key. Turning a passphrase into a lock uses Argon2id, a method that is slow and uses a lot of memory on purpose, so that guessing passphrases by machine is expensive.
- Fingerprints (the short names that identify pieces) are made with SHA-256, a hash. A **hash** turns any data into a fixed-size code, and cannot be run backward. On an encrypted drive, a piece's name is also mixed with the drive key, so the storage company cannot check whether you hold a file it already knows.
- The code comes from libsodium, a widely reviewed open-source library. JeffDrive writes none of its own encryption.

**Why a quantum computer matters little here.** A large quantum computer could break the public-key methods used to set up most internet connections. It is not expected to break methods like the ones above. For a method that uses a secret key, a quantum computer's best known attack only halves the effective key size. A 256-bit key then still has about 128 bits of strength, which is far beyond any attack. Your passphrase is the weakest part of any drive, so choose a long one.

The keys that open the bucket are kept in your computer's own password store, never in a plain settings file. Requests to the service are signed with a keyed hash (HMAC-SHA-256), and the secret key itself is never sent.

## What protects the connection

On an encrypted drive, files are already encrypted before they are sent. The connection is encrypted as well, so that no one on the way can read the requests, see which pieces you fetch, or change what is sent.

The connection uses **TLS** (Transport Layer Security), the same method used by websites. At the start of a connection, the two sides agree on a shared secret. This step is called the **key exchange**. Today's usual key exchange could be broken by a future quantum computer. An attacker could record encrypted traffic now and break it later. This is called "harvest now, decrypt later".

The answer is a **hybrid** key exchange. It combines a classic exchange with a post-quantum one (ML-KEM, a method designed to resist quantum computers). To read the traffic, an attacker has to break both. The group that does this is named X25519MLKEM768.

### What JeffDrive does and does not decide

JeffDrive sets no preference. It does not ask for a particular key exchange or cipher, and it does not require one. The system's TLS library offers the hybrid key exchange by default from OpenSSL 3.5 on, and the storage service chooses from what is offered. Many services do not support a hybrid exchange yet; for those, the connection works the way it always has, with the best protection the service agrees to. No setting makes a connection fail that would work without it.

On Windows, the system's own TLS library decides, and JeffDrive cannot read what it agreed. There the row shows only that the connection is encrypted. It never claims more than JeffDrive could read from the library.

### Where you can see it

The Drives tab in Settings has a **Connection** row. It describes the most recent connection to your storage service, for example "Encrypted in transit (TLS 1.3), with protection against future quantum computers". It names the protection only when the encryption library reported it, and only when the connection used TLS 1.3 with a known hybrid group. Until the first connection after the program starts, it says "Not connected yet".

## What is not protected

- **A drive with encryption turned off.** Files are sent as they are. Only the connection protects them, and that is protected against quantum computers only when the service agrees to a hybrid exchange.
- **Share links.** A share link uploads a readable copy of one file. That copy is not encrypted.
- **Files on your computer.** JeffDrive does not encrypt the folder on your disk. Use your system's disk encryption for that.
- **What the storage company can see.** How much you store, roughly how many pieces, how many computers share the drive, when you sync, and from which internet address. Encryption does not hide those.
- **A lost or weak passphrase.** If both the passphrase and the recovery key are lost, nobody can recover the files. A short passphrase can be guessed, however strong the method.
- **A computer that has been taken over.** A program running on your computer under your account can read whatever you can read.
- **Signatures on releases.** A signature is the check that a download really came from us. A conventional signature could be forged by a future quantum computer. Releases are not yet signed with a post-quantum scheme. We plan to adopt one when the tools are mature.
