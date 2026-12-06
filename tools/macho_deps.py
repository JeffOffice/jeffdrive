#!/usr/bin/env python3
"""Checks every program and library inside a JeffDrive.app (the macOS packaging rule), with the Mac's own otool, lipo, and vtool.

    tools/macho_deps.py <JeffDrive.app> [--allow packaging/macos/allowed-libs.txt] [--max-minos 13.0] [--list]
    tools/macho_deps.py --archives <libX.a>... --max-minos 13.0

For each Mach-O file in the bundle (found by its first bytes; links are skipped):
  - every library it loads is the system's (/System/..., /usr/lib/...) or a file inside the bundle, found through @rpath, @executable_path, or
    @loader_path (so nothing is taken from Homebrew, from the Qt folder, or from the build folder);
  - every run path (LC_RPATH) starts with @ and leads into the bundle, and its own install name (a library's) is not an absolute path;
  - the system version it needs is not newer than --max-minos (the Info.plist's LSMinimumSystemVersion), a library built on a newer system
    would not load on the oldest Mac the program supports;
  - with --allow, the files are exactly the list (a path from Contents/, one per line, # starts a comment): an extra file, such as a
    Qt plugin that nothing here uses, or a missing one is a problem.
--archives checks static libraries instead: each object inside one needs no newer macOS than --max-minos. (A program made from objects built for a
newer system, such as Homebrew's OpenSSL, still says the older version itself, so only its libraries can show it.)
Prints "problem: ..." lines, then one summary line "macho: N files, archs ..., newest minos ...", and exits 1 if there was a problem.
Python 3.9 is enough (the Command Line Tools'); run it with -I.
"""
import os
import re
import subprocess
import sys

MAGICS = {b'\xfe\xed\xfa\xce', b'\xfe\xed\xfa\xcf', b'\xce\xfa\xed\xfe', b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\xbe\xba\xfe\xca'}


def run(cmd):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True)
    if r.returncode != 0:
        raise RuntimeError('%s failed: %s' % (' '.join(cmd), r.stderr.strip()))
    return r.stdout


def parse_libs(text):
    """otool -L: the libraries a file names, in order (the first line is the file's own name; a library's own install name comes first)."""
    out = []
    for line in text.splitlines()[1:]:
        m = re.match(r'^\s+(\S.*?) \(compatibility version', line)
        if m:
            out.append(m.group(1))
    return out


def parse_id(text):
    """otool -D: a library's install name, or None. (A file with several architectures has a header line "file (architecture arm64):" before each.)"""
    for line in text.splitlines():
        s = line.strip()
        if s and not s.endswith(':'):
            return s
    return None


def parse_rpaths(text):
    """otool -l: the paths of the LC_RPATH commands."""
    out = []
    cmd = None
    for line in text.splitlines():
        s = line.strip()
        if s.startswith('cmd '):
            cmd = s[4:].strip()
        elif cmd == 'LC_RPATH':
            m = re.match(r'^path (.*) \(offset \d+\)$', s)
            if m:
                out.append(m.group(1))
                cmd = None
    return out


def parse_minos(text):
    """otool -l: the system versions the file says it needs (LC_BUILD_VERSION minos, or the older LC_VERSION_MIN_MACOSX version)."""
    out = []
    cmd = None
    for line in text.splitlines():
        s = line.strip()
        if s.startswith('cmd '):
            cmd = s[4:].strip()
        elif cmd == 'LC_BUILD_VERSION' and s.startswith('minos '):
            out.append(s.split()[1])
        elif cmd == 'LC_VERSION_MIN_MACOSX' and s.startswith('version '):
            out.append(s.split()[1])
    return out


def version_tuple(v):
    return tuple(int(p) for p in v.split('.'))


def is_macho(path):
    if os.path.islink(path) or not os.path.isfile(path):
        return False
    with open(path, 'rb') as f:
        return f.read(4) in MAGICS


def inside(bundle_real, path):
    real = os.path.realpath(path)
    return real == bundle_real or real.startswith(bundle_real + os.sep)


def resolve_ref(ref, rpaths, loader_dir, exe_dir, bundle_real):
    """The file a load path names, if it is one inside the bundle (else None)."""
    def expand(p):
        return p.replace('@executable_path', exe_dir).replace('@loader_path', loader_dir)
    if ref.startswith('@rpath/'):
        for r in rpaths:
            cand = os.path.normpath(os.path.join(expand(r), ref[len('@rpath/'):]))
            if os.path.exists(cand) and inside(bundle_real, cand):
                return cand
        return None
    if ref.startswith('@executable_path/') or ref.startswith('@loader_path/'):
        cand = os.path.normpath(expand(ref))
        return cand if os.path.exists(cand) and inside(bundle_real, cand) else None
    return None


def check_file(path, bundle, bundle_real, exe_dir, tools, max_minos):
    """(problems, archs, newest minos) of one Mach-O file."""
    rel = os.path.relpath(path, bundle)
    problems = []
    lib_text = tools['libs'](path)
    libs = parse_libs(lib_text)
    own = parse_id(tools['id'](path))
    if own is not None:
        libs = [l for l in libs if l != own]   # (a library's own name is listed with the others, once for each architecture)
        if not (own.startswith('@rpath/') or own.startswith('@loader_path/') or own.startswith('@executable_path/')):
            problems.append('%s has the install name %s (not relative to the bundle)' % (rel, own))
    load = tools['load'](path)
    rpaths = parse_rpaths(load)
    loader_dir = os.path.dirname(path)
    for r in rpaths:
        if not r.startswith('@'):
            problems.append('%s has the run path %s (not relative to the bundle)' % (rel, r))
            continue
        target = os.path.normpath(r.replace('@executable_path', exe_dir).replace('@loader_path', loader_dir))
        if not inside(bundle_real, target):
            problems.append('%s has the run path %s, which leads out of the bundle' % (rel, r))
    for lib in libs:
        norm = os.path.normpath(lib)   # ("/usr/lib/../x" is /usr/x, not the system's)
        if norm.startswith('/System/') or norm.startswith('/usr/lib/'):
            continue
        if resolve_ref(lib, rpaths, loader_dir, exe_dir, bundle_real) is None:
            problems.append('%s loads %s, which is neither the system\'s nor in the bundle' % (rel, lib))
    newest = '0'
    for v in parse_minos(load):
        if version_tuple(v) > version_tuple(newest):
            newest = v
    if max_minos and version_tuple(newest) > version_tuple(max_minos):
        problems.append('%s needs macOS %s, newer than %s' % (rel, newest, max_minos))
    archs = tools['archs'](path).split()
    return problems, archs, newest


def check_archive(path, max_minos, tools=None):
    """(problems, number of objects) of one static library: every object's system version against max_minos (otool -l prints them all, each under
    a line "libx.a(object.o):")."""
    if tools is None:
        tools = {'load': lambda p: run(['otool', '-l', p])}
    problems = []
    count = 0
    name = None
    block = []

    def finish():
        nonlocal count
        if name is None:
            return
        count += 1
        for v in parse_minos('\n'.join(block)):
            if max_minos and version_tuple(v) > version_tuple(max_minos):
                problems.append('%s(%s) was built for macOS %s, newer than %s' % (path, name, v, max_minos))
                break
    for line in tools['load'](path).splitlines():
        m = re.match(r'^.*\((.+\.o)\):$', line)
        if m:
            finish()
            name, block = m.group(1), []
        else:
            block.append(line)
    finish()
    if count == 0:
        problems.append('%s holds no object files' % path)
    return problems, count


def read_allowed(path):
    with open(path, encoding='utf-8') as f:
        return [l.strip() for l in f if l.strip() and not l.strip().startswith('#')]


def check_bundle(bundle, allow=None, max_minos=None, tools=None):
    """(problems, files, archs, newest minos) for a whole bundle."""
    if tools is None:
        tools = {
            'libs': lambda p: run(['otool', '-L', p]),
            'id': lambda p: run(['otool', '-D', p]),
            'load': lambda p: run(['otool', '-l', p]),
            'archs': lambda p: run(['lipo', '-archs', p]),
        }
    bundle = os.path.abspath(bundle)
    bundle_real = os.path.realpath(bundle)
    contents = os.path.join(bundle, 'Contents')
    exe_dir = os.path.join(contents, 'MacOS')
    files = []
    for root, dirs, names in os.walk(bundle):
        for n in sorted(names):
            p = os.path.join(root, n)
            if is_macho(p):
                files.append(p)
    problems = []
    archs_all = set()
    arch_sets = {}
    newest_all = '0'
    for p in sorted(files):
        try:
            pr, archs, newest = check_file(p, bundle, bundle_real, exe_dir, tools, max_minos)
        except RuntimeError as e:
            problems.append(str(e))
            continue
        problems += pr
        arch_sets[os.path.relpath(p, bundle)] = tuple(sorted(archs))
        archs_all.update(archs)
        if version_tuple(newest) > version_tuple(newest_all):
            newest_all = newest
    if len(set(arch_sets.values())) > 1:
        problems.append('the files do not all have the same architectures: ' + '; '.join(sorted(set(','.join(v) for v in arch_sets.values()))))
    if allow is not None:
        have = set(os.path.relpath(p, contents) for p in files if p.startswith(contents + os.sep))
        outside = [p for p in files if not p.startswith(contents + os.sep)]
        for p in outside:
            problems.append('%s is outside Contents' % os.path.relpath(p, bundle))
        for extra in sorted(have - set(allow)):
            problems.append('%s is in the bundle but not on packaging/macos/allowed-libs.txt' % extra)
        for missing in sorted(set(allow) - have):
            problems.append('%s (packaging/macos/allowed-libs.txt) is not in the bundle' % missing)
    return problems, [os.path.relpath(p, contents) for p in sorted(files) if p.startswith(contents + os.sep)], sorted(archs_all), newest_all


def main(argv):
    args = argv[1:]
    bundle = None
    allow = None
    max_minos = None
    listing = False
    archives = None
    i = 0
    while i < len(args):
        a = args[i]
        if a == '--archives':
            archives = []; i += 1
            while i < len(args) and not args[i].startswith('--'):
                archives.append(args[i]); i += 1
        elif a == '--allow':
            allow = read_allowed(args[i + 1]); i += 2
        elif a == '--max-minos':
            max_minos = args[i + 1]; i += 2
        elif a == '--list':
            listing = True; i += 1
        elif bundle is None:
            bundle = a; i += 1
        else:
            print('usage: macho_deps.py <JeffDrive.app> [--allow FILE] [--max-minos X.Y] [--list]', file=sys.stderr)
            return 2
    if archives is not None:
        if not archives or not max_minos:
            print('usage: macho_deps.py --archives <libX.a>... --max-minos X.Y', file=sys.stderr)
            return 2
        problems, objects = [], 0
        for a in archives:
            try:
                pr, n = check_archive(a, max_minos)
            except RuntimeError as e:
                pr, n = [str(e)], 0
            problems += pr
            objects += n
        for p in problems[:20]:
            print('problem: ' + p)
        if len(problems) > 20:
            print('problem: ... and %d more' % (len(problems) - 20))
        print('archives: %d libraries, %d objects, none newer than macOS %s' % (len(archives), objects, max_minos) if not problems else 'archives: %d problems' % len(problems))
        return 1 if problems else 0
    if not bundle or not os.path.isdir(os.path.join(bundle, 'Contents')):
        print('usage: macho_deps.py <JeffDrive.app> [--allow FILE] [--max-minos X.Y] [--list]', file=sys.stderr)
        return 2
    problems, files, archs, newest = check_bundle(bundle, allow, max_minos)
    if listing:
        for f in files:
            print(f)
    for p in problems:
        print('problem: ' + p)
    print('macho: %d files, archs %s, newest minos %s' % (len(files), ','.join(archs) or 'none', newest))
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
