#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""Tells Bing, Yandex and the other IndexNow search engines that the pages of the site are new or have changed.

Run it after a deploy that changes the pages around the game (client/web), once they are live:
    python3 tools/indexnow.py            # every page of the sitemap
    python3 tools/indexnow.py /ru/ /en/  # these pages only

The key is the name of the file client/web/<key>.txt, whose content is the key itself: it is served at the root of the
site, which proves to the search engines that whoever sends the pages owns it.
"""

import json
import re
import sys
import urllib.request
import xml.etree.ElementTree as ET
from pathlib import Path

HOST = 'preferans.pro'
SITE = f'https://{HOST}'
WEB = Path(__file__).resolve().parent.parent / 'client' / 'web'


def key():
    keys = [file.stem for file in WEB.glob('*.txt') if re.fullmatch(r'[0-9a-f]{32}', file.stem)]
    if len(keys) != 1:
        sys.exit(f'expected one key file <32 hex digits>.txt in {WEB}, found {len(keys)}')
    return keys[0]


def sitemap_urls():
    ns = {'s': 'http://www.sitemaps.org/schemas/sitemap/0.9'}
    return [loc.text for loc in ET.parse(WEB / 'sitemap.xml').getroot().findall('s:url/s:loc', ns)]


def main(paths):
    urls = [SITE + path for path in paths] if paths else sitemap_urls()
    k = key()
    body = json.dumps({'host': HOST, 'key': k, 'keyLocation': f'{SITE}/{k}.txt', 'urlList': urls}).encode()
    request = urllib.request.Request('https://api.indexnow.org/indexnow', data=body,
                                     headers={'Content-Type': 'application/json; charset=utf-8'})
    try:
        with urllib.request.urlopen(request, timeout=30) as response:
            print(f'{response.status}: {len(urls)} pages sent')
    except urllib.error.HTTPError as error:
        # 403: the key file isn't on the site (not deployed yet); 422: a URL isn't of the host
        sys.exit(f'{error.code} {error.reason}: {error.read().decode(errors="replace")}')
    for url in urls:
        print(' ', url)


if __name__ == '__main__':
    main(sys.argv[1:])
