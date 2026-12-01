// drivexport: writes a JeffDrive drive's files to an ordinary folder, from the bucket alone. No JeffDrive app, window, or
// computer's records are needed, so it can be used years from now. It only reads the bucket. See engine/export.h for the export
// and tools/drivexport_cli.h for what this program does around it (run it with --help).
#include "drivexport_cli.h"

int main(int argc, char **argv) {
    jd::cli::hardenProcess();
    jd::cli::Io io = jd::cli::realIo();
    return jd::cli::run(std::vector<std::string>(argv + 1, argv + argc), io);
}
