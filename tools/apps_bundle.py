#!/usr/bin/env python3
"""apps_bundle.py - make PicoMultiLoader-all-apps.zip: every PicoCalc app in one zip, at its latest version.

    python tools/apps_bundle.py [OUT_DIR]          # default OUT_DIR: build-bundle/

For each app in APPS below, it finds the newest GitHub release that has the app's PicoMultiLoader
zip(s), downloads them with the GitHub CLI (gh), and unzips them all into one tree. Unzipped onto
the root of the SD card, that tree installs every app at once: each app is a folder with its
app.ini, icon.bmp and firmware for each board it supports (docs/apps.md). Home shows on each board
only the apps that have a binary for it.

When an app publishes one zip per board (picocalc-studio), the zips are merged: the files are
the same apart from the firmware, and app.ini gets every board's binary.<board> line.

The zip also has APPS.txt, the list of apps with the version and the release each came from.
Every app folder is checked as the loader reads it (tools/pml_app.py check).
To add an app, add its repository and the pattern of its PML zip asset(s) to APPS.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pml_app  # noqa: E402

OWNER = 'hexadevti'
BUNDLE = 'PicoMultiLoader-all-apps.zip'

# repository, the asset name pattern(s) of its PicoMultiLoader app zip(s) (all must be in one release)
APPS = [
    ('PicoMultiLoader', [r'^PicoMultiLoader-v[\d.]+-apps\.zip$']),  # Calculator, Image Editor, ...
    ('emu8', [r'^emu8-picocalc-pml-v[\d.]+\.zip$']),
    ('emu16', [r'^emu16-pml-v[\d.]+\.zip$']),
    ('pico-386', [r'^pico-386-pml-v[\d.]+\.zip$']),
    ('pico-amiga', [r'^pico-amiga-pml-v[\d.]+\.zip$']),
    ('pico-mac', [r'^pico-mac-pml-v[\d.]+\.zip$']),
    ('pico-craft', [r'^pico-craft-pml-v[\d.]+\.zip$']),
    ('picocalc-studio', [r'^picocalc-studio-[\d.]+-rp2350\.zip$', r'^picocalc-studio-[\d.]+-esp32p4\.zip$']),
]


def gh(*args):
    return subprocess.run(['gh', *args], check=True, capture_output=True, text=True).stdout


def latest_release(repo, patterns):
    """(tag, [asset names]) of the newest published release that has an asset for every pattern."""
    tags = gh('release', 'list', '--repo', f'{OWNER}/{repo}', '--limit', '30', '--exclude-drafts',
              '--exclude-pre-releases', '--json', 'tagName', '--jq', '.[].tagName').split()
    for tag in tags:
        assets = gh('release', 'view', tag, '--repo', f'{OWNER}/{repo}', '--json', 'assets',
                    '--jq', '.assets[].name').split('\n')
        found = [next((a for a in assets if re.match(p, a)), None) for p in patterns]
        if all(found):
            return tag, found
    raise SystemExit(f'{repo}: no release has {", ".join(patterns)}')


def merge_ini(old, new):
    """app.ini `old` with the binary.<board> lines of `new` it lacks, and the union of both boards."""
    def values(text):
        return {k.strip().lower(): v.strip() for k, v in
                (line.split('=', 1) for line in text.splitlines() if '=' in line and line.strip()[:1] not in ';#[')}
    a, b = values(old), values(new)
    lines = old.rstrip('\n').split('\n')
    boards = [x.strip() for x in a.get('board', '').split(',') if x.strip()]
    boards += [x.strip() for x in b.get('board', '').split(',') if x.strip() and x.strip() not in boards]
    for i, line in enumerate(lines):
        if '=' in line and line.split('=', 1)[0].strip().lower() == 'board':
            lines[i] = line.split('=', 1)[0] + '= ' + ', '.join(boards)
    at = max(i for i, line in enumerate(lines) if line.split('=', 1)[0].strip().lower().startswith('binary'))
    for key in sorted(k for k in b if k.startswith('binary.') and k not in a):
        at += 1
        lines.insert(at, f'{key:<15}= {b[key]}')
    return '\n'.join(lines) + '\n'


def unzip_into(zpath, root):
    """Unzip, merging app.ini files that are already there; any other clash must be the same file."""
    with zipfile.ZipFile(zpath) as z:
        for info in z.infolist():
            name = info.filename.replace('\\', '/')
            if name.endswith('/'):
                continue
            dest = os.path.join(root, *name.split('/'))
            data = z.read(info)
            if os.path.exists(dest):
                with open(dest, 'rb') as f:
                    have = f.read()
                if have == data:
                    continue
                if os.path.basename(dest).lower() != 'app.ini':
                    raise SystemExit(f'{os.path.basename(zpath)}: {name} differs from the copy already there')
                data = merge_ini(have.decode('latin-1'), data.decode('latin-1')).encode('latin-1')
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            with open(dest, 'wb') as f:
                f.write(data)


def main():
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(repo_root, 'build-bundle'))
    tree = os.path.join(out, 'sdcard')
    shutil.rmtree(tree, ignore_errors=True)
    os.makedirs(tree)
    manifest = []
    with tempfile.TemporaryDirectory() as dl:
        for repo, patterns in APPS:
            tag, assets = latest_release(repo, patterns)
            print(f'{repo} {tag}: {", ".join(assets)}')
            before = set(os.listdir(tree))
            for asset in assets:
                gh('release', 'download', tag, '--repo', f'{OWNER}/{repo}', '--pattern', asset, '--dir', dl,
                   '--clobber')
                unzip_into(os.path.join(dl, asset), tree)
            folders = sorted(set(os.listdir(tree)) - before) or ['(merged into existing folders)']
            manifest.append(f'{repo:<16} {tag:<16} {", ".join(folders)}\n'
                            f'{"":<16} https://github.com/{OWNER}/{repo}/releases/tag/{tag}')

    problems = 0
    for folder in sorted(os.listdir(tree)):
        errors, warnings = pml_app.check(os.path.join(tree, folder))
        for msg in errors:
            print(f'  {folder}: ERROR {msg}')
        for msg in warnings:
            print(f'  {folder}: warning {msg}')
        problems += len(errors)
    if problems:
        raise SystemExit(f'{problems} error(s): the bundle was not written')

    with open(os.path.join(tree, 'APPS.txt'), 'w', newline='\r\n') as f:
        f.write('PicoMultiLoader: all apps. Unzip onto the root of the SD card.\n'
                'Each folder is one app; Home shows the ones that run on your board.\n'
                'No ROMs or copyrighted system disks are included: emulators need your own.\n\n')
        f.write('\n'.join(manifest) + '\n')
    zpath = os.path.join(out, BUNDLE)
    with zipfile.ZipFile(zpath, 'w', zipfile.ZIP_DEFLATED) as z:
        for base, dirs, files in os.walk(tree):
            dirs.sort()
            for name in sorted(files):
                full = os.path.join(base, name)
                z.write(full, os.path.relpath(full, tree).replace(os.sep, '/'))
    print(f'{zpath}: {os.path.getsize(zpath) / 1048576:.1f} MB')


if __name__ == '__main__':
    main()
