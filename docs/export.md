# Export from the command line

`drivexport` writes a drive's files to an ordinary folder. It needs only the bucket and, for an encrypted drive, the passphrase or recovery key. It does not need the JeffDrive app, and it never writes to the bucket. Run `drivexport --help` for the full list of options.

## What it needs

- The program, `drivexport`, built with the rest of JeffDrive.
- The bucket's settings, in environment variables (names only here; put your own values in them):
  `JD_S3_ENDPOINT`, `JD_S3_BUCKET`, `JD_S3_ACCESS_KEY`, and `JD_S3_SECRET_KEY` are required.
  `JD_S3_REGION` (default `us-east-1`), `JD_S3_PREFIX` (the drive's own area of the bucket), `JD_S3_PATH_STYLE` (`0` for bucket-name addressing), `JD_S3_INSECURE` (`1` to allow plain http to another computer), and `JD_S3_TMP` (a folder for scratch files) are optional.
- The passphrase or recovery key, if the drive is encrypted. It is typed with nothing shown, piped in on standard input, or read from a file with `--key-file`. It is never taken from an argument and never printed. Keep a key file readable by you alone (`chmod 600`); the program warns if others can read it.
- An empty folder (or one that does not exist yet) to write into.

## Example

```
export JD_S3_ENDPOINT=https://s3.example.com
export JD_S3_BUCKET=my-bucket
export JD_S3_ACCESS_KEY=...      # your own values
export JD_S3_SECRET_KEY=...
drivexport --as-of 2026-11-27T12:00:00Z --key-file ~/drive-key.txt ~/Restored
```

`--as-of` takes `YYYY-MM-DD` (the end of that day, your local time) or `YYYY-MM-DDTHH:MM[:SS]` with an optional `Z` or offset such as `+02:00`. `--folder PATH` exports only one folder of the drive. If the export is stopped, run the same command again on the same folder to finish it.

## Exit codes

- `0`: every file was written or was already there, and nothing is incomplete.
- `1`: a file failed, the run was stopped (Ctrl-C once stops at the next safe point; twice quits at once), or the export is incomplete.
- `2`: it did not start (wrong passphrase, bad settings or arguments, a destination that is not allowed).

## What "incomplete" means

A computer's record of its changes is a numbered series of objects in the bucket. If one of them is missing or cannot be read, the objects after it cannot be used either, so files recorded after that point are missing from the export even though everything readable was written. The program then prints the summary as usual, says how many record objects were affected, and exits with 1. Nothing is hidden: an incomplete export is never reported as a success. Fix the bucket (restore the missing object from a backup of the bucket, if there is one) and run the same command again.
