#!/usr/bin/env python3
"""What the About page's manifest (resources/licenses/manifest.json) says, for the packaging scripts that have no JSON reader of their own.

    tools/manifest_texts.py <manifest.json> <platform>       the license text files a package for that system carries, one per line, sorted
                                                              (a component with a "platforms" list that leaves the system out is left out;
                                                              "A+B" is two files; LICENSE and ADDITIONAL-TERMS.md are not listed: they are
                                                              the repository's own files, shipped beside the texts)
    tools/manifest_texts.py <manifest.json> --version <id>    the version the manifest gives that component
    tools/manifest_texts.py <manifest.json> <platform> --owners <owners-file> <path>
                                                              the text files of the parts an owners file (packaging/macos/macho-owners.txt)
                                                              names for that file path, one per line; exit 1 with the reason on stderr when no line
                                                              matches, or a part named is not in the manifest or does not ship on that system

The platform names are the manifest's: linux, windows, macos. (The Windows installer script reads the same rule in PowerShell.)
"""
import fnmatch
import json
import sys


def texts(manifest, platform):
    out = set()
    for c in manifest['components']:
        if 'platforms' in c and platform not in c['platforms']:
            continue
        for t in c['text'].split('+'):
            if t not in ('LICENSE', 'ADDITIONAL-TERMS.md'):
                out.add(t)
    return sorted(out)


def owners(manifest, platform, owners_text, path):
    """The text files of the parts the owners lines name for path; raises ValueError with the reason when there are none or a part does not ship."""
    parts = {c['id']: c for c in manifest['components']}
    out = set()
    found = False
    for line in owners_text.splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        pattern, _, part = line.partition('|')
        if not part or not fnmatch.fnmatchcase(path, pattern):
            continue
        found = True
        if part not in parts:
            raise ValueError('%s: the owners file names %s, which is not a part of the manifest' % (path, part))
        c = parts[part]
        if 'platforms' in c and platform not in c['platforms']:
            raise ValueError('%s: its part %s is not marked for %s' % (path, part, platform))
        out.update(t for t in c['text'].split('+') if t not in ('LICENSE', 'ADDITIONAL-TERMS.md'))
    if not found:
        raise ValueError('%s: no part of the manifest covers this file (add a line to the owners file)' % path)
    return sorted(out)


def main(argv):
    if len(argv) == 6 and argv[3] == '--owners':
        with open(argv[1], encoding='utf-8') as f:
            m = json.load(f)
        with open(argv[4], encoding='utf-8') as f:
            o = f.read()
        try:
            print('\n'.join(owners(m, argv[2], o, argv[5])))
        except ValueError as e:
            print('manifest_texts: %s' % e, file=sys.stderr)
            return 1
        return 0
    if len(argv) == 3:
        with open(argv[1], encoding='utf-8') as f:
            m = json.load(f)
        print('\n'.join(texts(m, argv[2])))
        return 0
    if len(argv) == 4 and argv[2] == '--version':
        with open(argv[1], encoding='utf-8') as f:
            m = json.load(f)
        for c in m['components']:
            if c['id'] == argv[3]:
                print(c['version'])
                return 0
        print('manifest_texts: no component %s' % argv[3], file=sys.stderr)
        return 1
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv))
