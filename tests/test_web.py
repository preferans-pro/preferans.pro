# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""The pages around the game (client/web) and the head of the game's page: what search engines read."""

import html
import json
import re
import shutil
import subprocess
import urllib.parse
import xml.etree.ElementTree as ET
from html.parser import HTMLParser
from pathlib import Path

import pytest

SITE = 'https://preferans.pro'
SITEMAP_NS = {'s': 'http://www.sitemaps.org/schemas/sitemap/0.9', 'x': 'http://www.w3.org/1999/xhtml'}


class Head(HTMLParser):
    """The parts of a page a search engine looks at"""

    def __init__(self):
        super().__init__()
        self.lang = None
        self.title = ''
        self.description = None
        self.canonical = None
        self.alternates = {}
        self.json_ld = []
        self.h1 = 0
        self._in = None

    def handle_starttag(self, tag, attrs):
        attrs = dict(attrs)
        if tag == 'html':
            self.lang = attrs.get('lang')
        elif tag == 'title':
            self._in = 'title'
        elif tag == 'h1':
            self.h1 += 1
        elif tag == 'meta' and attrs.get('name') == 'description':
            self.description = attrs.get('content')
        elif tag == 'link' and attrs.get('rel') == 'canonical':
            self.canonical = attrs.get('href')
        elif tag == 'link' and attrs.get('rel') == 'alternate' and 'hreflang' in attrs:
            self.alternates[attrs['hreflang']] = attrs['href']
        elif tag == 'script' and attrs.get('type') == 'application/ld+json':
            self._in = 'json_ld'
            self.json_ld.append('')

    def handle_endtag(self, tag):
        if tag in ('title', 'script'):
            self._in = None

    def handle_data(self, data):
        if self._in == 'title':
            self.title += data
        elif self._in == 'json_ld':
            self.json_ld[-1] += data


@pytest.fixture(scope='module')
def web(project_dir):
    return Path(project_dir) / 'client' / 'web'


@pytest.fixture(scope='module')
def pages(project_dir, web):
    """Every URL of the sitemap with the head of its page"""
    tree = ET.parse(web / 'sitemap.xml')
    result = {}
    for url in tree.getroot().findall('s:url', SITEMAP_NS):
        loc = url.find('s:loc', SITEMAP_NS).text
        assert loc.startswith(SITE + '/') and loc.endswith('/'), loc
        path = loc.removeprefix(SITE)
        file = (Path(project_dir) / 'client' / 'resources' / 'html' / 'index.html.in' if path == '/'
                else web / path.strip('/') / 'index.html')
        assert file.is_file(), f'{loc}: no {file}'
        head = Head()
        head.feed(file.read_text(encoding='utf-8'))
        sitemap_alternates = {link.get('hreflang'): link.get('href') for link in url.findall('x:link', SITEMAP_NS)}
        result[loc] = (head, sitemap_alternates)
    return result


def test_sitemap_has_the_pages(pages):
    assert set(pages) == {f'{SITE}{p}' for p in ('/', '/ru/', '/ua/', '/en/', '/ru/rules/', '/ua/rules/', '/en/rules/')}


@pytest.mark.parametrize('page', ['404.html', *(f'{lang}/{kind}index.html'
                                              for lang in ('en', 'ru', 'ua') for kind in ('', 'rules/'))])
def test_public_pages_use_the_shared_logo(web, page):
    html = (web / page).read_text(encoding='utf-8')
    wordmark = 'PREFERANS' if page.startswith('en/') else 'ПРЕФЕРАНС'
    assert 'href="/preferans-logo.css"' in html
    assert 'class="preferans-logo' in html
    assert f'class="preferans-logo-title">{wordmark}<' in html


def test_game_loading_screen_uses_the_shared_logo(project_dir):
    shell = Path(project_dir) / 'client' / 'resources' / 'html' / 'index.html.in'
    html = shell.read_text(encoding='utf-8')
    assert 'href="/preferans-logo.css"' in html
    assert 'class="preferans-logo' in html
    assert 'class="preferans-logo-title">ПРЕФЕРАНС<' in html


def test_every_page_has_a_title_description_canonical_and_heading(pages):
    for loc, (head, _) in pages.items():
        assert head.lang in ('ru', 'uk', 'en'), loc
        assert 10 <= len(head.title.strip()) <= 70, (loc, head.title)
        # Bing calls a description of more than 160 characters an error
        assert head.description and 50 <= len(head.description) <= 160, (loc, len(head.description))
        assert head.canonical == loc, loc
        assert head.h1 == 1, loc
    assert len({head.title.strip() for head, _ in pages.values()}) == len(pages)
    assert len({head.description for head, _ in pages.values()}) == len(pages)


def test_sitemap_entries_have_lastmod(web):
    tree = ET.parse(web / 'sitemap.xml')
    for url in tree.getroot().findall('s:url', SITEMAP_NS):
        loc = url.find('s:loc', SITEMAP_NS).text
        lastmod = url.find('s:lastmod', SITEMAP_NS)
        assert lastmod is not None and re.fullmatch(r'\d{4}-\d{2}-\d{2}', lastmod.text or ''), loc


def test_game_page_links_localized_pages_without_bot_sniffing(project_dir):
    html = (Path(project_dir) / 'client' / 'resources' / 'html' / 'index.html.in').read_text(encoding='utf-8')
    for path in ('/ru/', '/ua/', '/en/', '/ru/rules/'):
        assert f'href="{path}"' in html
    assert 'navigator.userAgent' not in html


def test_links_to_the_game_keep_one_address(web):
    # The language and the sign-up go in the fragment: a query would be another address of the game for search engines
    files = [*web.glob('*.html'), *web.glob('*/index.html'), *web.glob('*/rules/index.html')]
    assert files
    for file in files:
        html = file.read_text(encoding='utf-8')
        assert not re.search(r'href="/\?', html), file
    clean = [line for line in (web / 'robots.txt').read_text(encoding='utf-8').splitlines()
             if line.startswith('Clean-param:')]
    assert clean and {'lang', 'signup'} <= set(clean[0].split()[1].split('&'))


def test_game_page_reads_the_link_and_picks_the_language(project_dir):
    # Runs the link and language script of the game's page against fake browser objects
    if shutil.which('node') is None:
        pytest.skip('node is not installed')
    script = Path(project_dir) / 'tests' / 'test_game_page.js'
    result = subprocess.run(['node', str(script)], cwd=project_dir, capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stdout + result.stderr


def test_links_to_the_game_carry_the_language_and_the_sign_up_in_the_fragment(project_dir, web):
    shell = Path(project_dir) / 'client' / 'resources' / 'html' / 'index.html.in'
    accepted = re.search(r'var languages = \[([^\]]*)\]', shell.read_text(encoding='utf-8'))
    assert accepted
    names = set(re.findall(r'"([^"]+)"', accepted.group(1)))
    expected = {'en': 'english', 'ru': 'russian', 'ua': 'ukrainian'}
    assert set(expected.values()) <= names
    game_link = re.compile(r'(?:' + re.escape(SITE) + r')?/(?=[#?])(.*)', re.DOTALL)
    for file in [web / '404.html', *(web / lang / kind / 'index.html'
                                      for lang in expected for kind in ('.', 'rules'))]:
        page = file.relative_to(web).parts[0]
        links = [match.group(1) for href in re.findall(r'href="([^"]*)"', file.read_text(encoding='utf-8'))
                 if (match := game_link.fullmatch(html.unescape(href)))]
        if page != '404.html':
            assert links, f'{file}: no link to the game'
        for link in links:
            assert '?' not in link.removeprefix('#') and not link.startswith('?'), f'{file}: {link}'
            fragment = urllib.parse.parse_qs(link.removeprefix('#'), keep_blank_values=True)
            assert 'signup' in fragment or page == '404.html', f'{file}: {link}'
            if page != '404.html':
                assert fragment.get('lang') == [expected[page]], f'{file}: {link}'


def test_hreflang_goes_both_ways(pages):
    for loc, (head, sitemap_alternates) in pages.items():
        assert set(head.alternates) == {'ru', 'uk', 'en', 'x-default'}, loc
        # a page is the one of its language, or the one for any language (the game: it picks the language itself)
        assert loc in (head.alternates[head.lang], head.alternates['x-default']), loc
        assert head.alternates == sitemap_alternates, loc
        for lang, other in head.alternates.items():
            assert other in pages, (loc, other)
            assert pages[other][0].alternates == head.alternates, (loc, other)


def test_json_ld_parses(pages):
    game, _ = pages[f'{SITE}/']
    assert game.json_ld
    for loc, (head, _) in pages.items():
        assert head.json_ld, loc
        for block in head.json_ld:
            data = json.loads(block)
            assert data['@context'] == 'https://schema.org', loc
    graph = json.loads(game.json_ld[0])['@graph']
    assert any('VideoGame' in item['@type'] for item in graph)


def test_robots_names_the_sitemap_and_hides_the_tools(web):
    robots = (web / 'robots.txt').read_text(encoding='utf-8').splitlines()
    assert f'Sitemap: {SITE}/sitemap.xml' in robots
    assert 'Disallow: /prefadmin/' in robots
    assert 'Disallow: /' not in robots


def test_the_files_the_pages_link_exist(web):
    for name in ('site.css', 'preferans-logo.css', 'preferans-logo.woff2', 'og.png', 'apple-touch-icon.png', '404.html'):
        assert (web / name).is_file(), name


@pytest.mark.parametrize(('lang', 'heading'), [
    ('en', 'Game statistics and deal history'),
    ('ua', 'Статистика ігор та історія роздач'),
    ('ru', 'Статистика игр и история сдач'),
])
def test_landing_pages_promote_statistics(web, lang, heading):
    html = (web / lang / 'index.html').read_text(encoding='utf-8')
    _, stats = html.split(f'<h2>{heading}</h2>', 1)
    screenshot = 'prefbuff-screenshot-en.png'
    assert f'<img class="screenshot" src="/{screenshot}"' in stats.split('<h2>', 1)[0]
    assert (web / screenshot).is_file()


@pytest.mark.parametrize('lang', ['en', 'ru', 'ua'])
def test_landing_pages_show_localized_screenshot(web, lang):
    screenshot = f'preferans-screenshot-{lang}.png'
    html = (web / lang / 'index.html').read_text(encoding='utf-8')
    assert f'<img class="screenshot" src="/{screenshot}"' in html
    assert (web / screenshot).is_file()
