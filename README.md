# JeffDrive

JeffDrive keeps a folder the same on all of your computers, using storage you rent or run yourself. It works with any storage service that speaks the S3 protocol, such as Amazon S3, Cloudflare R2, Backblaze B2, Wasabi, MinIO, and Garage. There is no JeffDrive server and no JeffDrive account: the only things involved are your computers and your bucket.

JeffDrive is part of the [JeffOffice](https://www.jeffoffice.com) family. It is a separate download with its own version number, and it works with no JeffOffice app installed.

**Nothing here can be downloaded or run yet.** JeffDrive is being designed and built in the open. The design, what version 1 will do, and how each step is measured are in [docs/design.md](docs/design.md).

## Building the app

The engine (`engine/`) needs no Qt. The desktop app (`app/`) needs Qt 6 (Core, Gui, Widgets, Svg, Network, and Test for its tests) and takes the JeffOffice look from one pinned commit of the [JeffOffice source](https://github.com/JeffOffice/jeffoffice) (`cmake/jdlook.cmake`). It is built whenever cmake finds Qt 6, and `-DJD_BUILD_APP=OFF` builds the engine alone.

    cmake -S . -B build -G Ninja -DCMAKE_PREFIX_PATH=/path/to/Qt/6.8.3/gcc_64
    ninja -C build jeffdrive jeffdriveapptests
    QT_QPA_PLATFORM=offscreen build/app/jeffdriveapptests

By default cmake fetches the pinned JeffOffice commit with git. To build with no network, pass `-DJD_JEFFOFFICE_DIR=<folder>`, a folder holding that commit's files (for example from `git archive <commit> | tar -x -C <folder>`). `tools/check.sh` reads `JD_QT` and `JD_JEFFOFFICE_DIR` from the environment and runs the app's tests after the engine's.

## License

JeffDrive is free software under the [GNU General Public License v3.0](LICENSE), with the [Additional Terms](ADDITIONAL-TERMS.md) that section 7 of the license allows. You may use, study, change, and share it. If you distribute a modified version, you must share its source under the same license, mark it as modified, and give it your own name. Copyright © 2026 JeffOffice LLC.

JeffDrive, JeffOffice, and their icons are trademarks of JeffOffice LLC. The license gives you the right to copy, change, and share the code; it does not give you the right to use these names or icons as your own product's name or brand.

The icon's letter is set in Montserrat, under the SIL Open Font License ([resources/fonts/OFL.txt](resources/fonts/OFL.txt)).
