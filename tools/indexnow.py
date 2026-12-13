#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""Tells Bing, Yandex and the other IndexNow search engines that the pages of the site are new or have changed.

Run it after a deploy that changes the pages around the game (client/web), once they are live:
    python3 tools/indexnow.py                     # every page of the sitemap
    python3 tools/indexnow.py /ru/ /en/           # these pages only
    python3 tools/indexnow.py --since <commit>    # pages changed between <commit> and HEAD
    python3 tools/indexnow.py --since HEAD~1 -n   # show what would be sent without posting

Works both in a git checkout (client/web/) and inside a deployed VPS release (client/).
The key is the name of the file <key>.txt in that directory, whose content is the key itself:
it is served at the root of the site, which proves to the search engines that whoever sends
the pages owns it.
"""

import argparse
import json
import re
import subprocess
import sys
import urllib.error
import urllib.request
import xml.etree.ElementTree as ET
from pathlib import Path

HOST = 'preferans.pro'
SITE = f'https://{HOST}'
ROOT = Path(__file__).resolve().parent.parent
SITEMAP_NS = {'s': 'http://www.sitemaps.org/schemas/sitemap/0.9'}


def find_web_dir(root: Path | None = None) -> Path:
    root = ROOT if root is None else root
    for candidate in (root / 'client' / 'web', root / 'client'):
        if (candidate / 'sitemap.xml').is_file():
            return candidate
    return root / 'client' / 'web'


def key(web: Path | None = None) -> str:
    web = find_web_dir() if web is None else web
    keys = [file.stem for file in web.glob('*.txt') if re.fullmatch(r'[0-9a-f]{32}', file.stem)]
    if len(keys) != 1:
        sys.exit(f'expected one key file <32 hex digits>.txt in {web}, found {len(keys)}')
    return keys[0]


def parse_sitemap(xml_text: str) -> dict[str, str | None]:
    root = ET.fromstring(xml_text)
    entries: dict[str, str | None] = {}
    for url in root.findall('s:url', SITEMAP_NS):
        loc_el = url.find('s:loc', SITEMAP_NS)
        if loc_el is None or not loc_el.text:
            continue
        loc = loc_el.text.strip()
        lastmod_el = url.find('s:lastmod', SITEMAP_NS)
        lastmod = lastmod_el.text.strip() if lastmod_el is not None and lastmod_el.text else None
        entries[loc] = lastmod or None
    return entries


def sitemap_urls(web: Path | None = None) -> list[str]:
    web = find_web_dir() if web is None else web
    return list(parse_sitemap((web / 'sitemap.xml').read_text(encoding='utf-8')))


def _git(root: Path, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(['git', '-C', str(root), *args], capture_output=True, text=True)


def _git_sitemap(root: Path, commit: str) -> dict[str, str | None]:
    res = _git(root, 'show', f'{commit}:client/web/sitemap.xml')
    if res.returncode != 0:
        return {}
    return parse_sitemap(res.stdout)


def changed_urls(since: str, to: str = 'HEAD', root: Path | None = None) -> list[str]:
    root = ROOT if root is None else root
    to_res = _git(root, 'rev-parse', '--verify', '--quiet', f'{to}^{{commit}}')
    if to_res.returncode != 0:
        sys.exit(f'unknown commit: {to}')
    to_sha = to_res.stdout.strip()

    since_res = _git(root, 'rev-parse', '--verify', '--quiet', f'{since}^{{commit}}')
    if since_res.returncode != 0:
        print(f'IndexNow: previous commit {since} is not in git history; using all sitemap pages', file=sys.stderr)
        return list(_git_sitemap(root, to_sha)) or sitemap_urls(find_web_dir(root))
    since_sha = since_res.stdout.strip()

    if since_sha == to_sha:
        return []

    diff = _git(
        root, 'diff', '--name-only', '--no-renames', '-z', since_sha, to_sha,
        '--', 'client/web', 'client/resources/html/index.html.in',
    )
    if diff.returncode != 0:
        sys.exit(f'git diff failed: {diff.stderr.strip()}')

    files = [path for path in diff.stdout.split('\0') if path]
    if not files:
        return []

    new_sitemap = _git_sitemap(root, to_sha)
    old_sitemap = _git_sitemap(root, since_sha)
    changed: set[str] = set()

    if 'client/web/sitemap.xml' in files or (not old_sitemap and new_sitemap):
        for loc, lastmod in new_sitemap.items():
            if loc not in old_sitemap or old_sitemap[loc] != lastmod:
                changed.add(loc)
        for loc in old_sitemap:
            if loc not in new_sitemap:
                changed.add(loc)

    known = set(new_sitemap) | set(old_sitemap)
    for rel in files:
        if rel == 'client/resources/html/index.html.in':
            loc = f'{SITE}/'
            if loc in known:
                changed.add(loc)
        elif rel.startswith('client/web/') and rel.endswith('/index.html'):
            subpath = rel.removeprefix('client/web/').removesuffix('index.html')
            loc = f'{SITE}/{subpath}'
            if loc in known:
                changed.add(loc)

    return [loc for loc in new_sitemap if loc in changed] + [
        loc for loc in old_sitemap if loc in changed and loc not in new_sitemap
    ]


def main(argv: list[str] | None = None) -> None:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        'paths',
        nargs='*',
        metavar='PATH',
        help='Site-relative paths to submit (e.g. /ru/ /en/). Defaults to all URLs in sitemap.xml.',
    )
    parser.add_argument(
        '--since',
        metavar='COMMIT',
        help='Only submit pages changed between COMMIT and --to (default HEAD).',
    )
    parser.add_argument(
        '--to',
        metavar='COMMIT',
        help='Target commit for --since (default: HEAD).',
    )
    parser.add_argument(
        '-n', '--dry-run',
        action='store_true',
        help='Print the URLs that would be sent without contacting IndexNow.',
    )
    args = parser.parse_args(argv)

    if args.since and args.paths:
        parser.error('cannot combine --since with explicit paths')
    if args.to and not args.since:
        parser.error('--to requires --since')
    for path in args.paths:
        if not path.startswith('/'):
            parser.error(f'path must start with /: {path}')

    if args.since:
        urls = changed_urls(args.since, args.to or 'HEAD')
        if not urls:
            print(f'0 pages changed since {args.since[:12]}; nothing to send')
            return
    elif args.paths:
        urls = [SITE + path for path in args.paths]
    else:
        urls = sitemap_urls()

    k = key()
    if args.dry_run:
        print(f'dry run: {len(urls)} pages would be sent')
        for url in urls:
            print(' ', url)
        return

    body = json.dumps({'host': HOST, 'key': k, 'keyLocation': f'{SITE}/{k}.txt', 'urlList': urls}).encode()
    request = urllib.request.Request(
        'https://api.indexnow.org/indexnow',
        data=body,
        headers={'Content-Type': 'application/json; charset=utf-8'},
    )
    try:
        with urllib.request.urlopen(request, timeout=30) as response:
            print(f'{response.status}: {len(urls)} pages sent')
    except urllib.error.HTTPError as error:
        # 403: the key file isn't on the site (not deployed yet); 422: a URL isn't of the host
        sys.exit(f'{error.code} {error.reason}: {error.read().decode(errors="replace")}')
    except urllib.error.URLError as error:
        sys.exit(f'IndexNow request failed: {error.reason}')
    for url in urls:
        print(' ', url)


if __name__ == '__main__':
    main()
