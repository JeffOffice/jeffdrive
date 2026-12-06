#!/usr/bin/env python3
"""What the About page's manifest (resources/licenses/manifest.json) says, for the packaging scripts that have no JSON reader of their own.

    tools/manifest_texts.py <manifest.json> <platform>       the license text files a package for that system carries, one per line, sorted
                                                              (a component with a "platforms" list that leaves the system out is left out;
                                                              "A+B" is two files; LICENSE and ADDITIONAL-TERMS.md are not listed: they are
                                                              the repository's own files, shipped beside the texts)
    tools/manifest_texts.py <manifest.json> --version <id>    the version the manifest gives that component

The platform names are the manifest's: linux, windows, macos. (The Windows installer script reads the same rule in PowerShell.)
"""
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


def main(argv):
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
