# Sourced by the test steps of build.yml (bash). On Windows it puts the MinGW and Qt folders on PATH, then names every DLL
# the program needs and where each is found, so a missing one shows in the log. Usage: . .github/ci-needs.sh build/drivetests
exe="$1"
if [ "$RUNNER_OS" = "Windows" ]; then
  exe="$exe.exe"
  PATH="$(cygpath -u "$IQTA_TOOLS")/mingw1310_64/bin:$(cygpath -u "$QT_ROOT_DIR")/bin:$PATH"
  export PATH
  echo "program: $exe"; ls -l "$exe" || echo "MISSING: $exe"
  echo "needs:"
  { objdump -p "$exe" | grep "DLL Name" | sed 's/.*DLL Name: //' | sort -u; } | while read -r dll; do
    printf '  %s -> ' "$dll"; { where "$dll" 2>/dev/null | head -n 1; } || true; echo
  done || true
fi
export QT_QPA_PLATFORM=offscreen JD_TEST_NAMES=1
