# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (c) 2025 Oleksandr Kozlov

"""The pages around the game (client/web) and the head of the game's page: what search engines read."""

import html
import importlib.util
import io
import json
import os
import re
import shutil
import subprocess
import sys
import urllib.error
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
        self.og_title = None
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
        elif tag == 'meta' and attrs.get('property') == 'og:title':
            self.og_title = attrs.get('content')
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


@pytest.mark.parametrize(('page', 'title'), [
    ('en/index.html', 'PREFERANS · Play online for free with friends'),
    ('ru/index.html', 'ПРЕФЕРАНС · Играть онлайн бесплатно с друзьями'),
    ('ua/index.html', 'ПРЕФЕРАНС · Грати онлайн безкоштовно з друзями'),
    ('en/rules/index.html', 'PREFERANS · Rules of Sochi preferans'),
    ('ru/rules/index.html', 'ПРЕФЕРАНС · Правила сочинки'),
    ('ua/rules/index.html', 'ПРЕФЕРАНС · Правила гри в сочинку'),
    ('404.html', 'ПРЕФЕРАНС · Страница не найдена'),
])
def test_public_page_titles(web, page, title):
    head = Head()
    head.feed((web / page).read_text(encoding='utf-8'))
    assert head.title == f'{title} | Preferans Pro'
    if page != '404.html':
        assert head.og_title == title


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


def test_game_page_mobile_input_bridge(project_dir):
    # Runs the mobile text input bridge and canvas touch handler against fake browser objects
    if shutil.which('node') is None:
        pytest.skip('node is not installed')
    script = Path(project_dir) / 'tests' / 'test_mobile_input.js'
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


def _load_indexnow(project_dir):
    spec = importlib.util.spec_from_file_location('indexnow', Path(project_dir) / 'tools' / 'indexnow.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_indexnow_help(project_dir):
    res = subprocess.run(
        [sys.executable, str(Path(project_dir) / 'tools' / 'indexnow.py'), '--help'],
        capture_output=True, text=True, check=True,
    )
    assert '--since' in res.stdout
    assert '--dry-run' in res.stdout


@pytest.mark.parametrize('args', [['ru/'], ['--since', 'HEAD', '/ru/'], ['--to', 'HEAD']])
def test_indexnow_argument_validation(project_dir, args):
    res = subprocess.run(
        [sys.executable, str(Path(project_dir) / 'tools' / 'indexnow.py'), *args],
        capture_output=True, text=True,
    )
    assert res.returncode == 2


def test_indexnow_find_web_dir_repo_and_release(project_dir, tmp_path):
    indexnow = _load_indexnow(project_dir)
    key_hex = 'a' * 32
    sitemap = (
        '<?xml version="1.0" encoding="UTF-8"?>'
        '<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">'
        '<url><loc>https://preferans.pro/</loc></url>'
        '</urlset>'
    )

    repo = tmp_path / 'repo'
    (repo / 'client' / 'web').mkdir(parents=True)
    (repo / 'client' / 'web' / 'sitemap.xml').write_text(sitemap, encoding='utf-8')
    (repo / 'client' / 'web' / f'{key_hex}.txt').write_text(key_hex, encoding='utf-8')
    repo_web = indexnow.find_web_dir(repo)
    assert repo_web == repo / 'client' / 'web'
    assert indexnow.key(repo_web) == key_hex
    assert indexnow.sitemap_urls(repo_web) == ['https://preferans.pro/']

    release = tmp_path / 'release'
    (release / 'client' / 'web').mkdir(parents=True)
    (release / 'client' / 'web' / 'preferans-logo.css').write_text('', encoding='utf-8')
    (release / 'client' / 'sitemap.xml').write_text(sitemap, encoding='utf-8')
    (release / 'client' / f'{key_hex}.txt').write_text(key_hex, encoding='utf-8')
    release_web = indexnow.find_web_dir(release)
    assert release_web == release / 'client'
    assert indexnow.key(release_web) == key_hex
    assert indexnow.sitemap_urls(release_web) == ['https://preferans.pro/']


def test_indexnow_changed_urls(project_dir, tmp_path):
    indexnow = _load_indexnow(project_dir)
    repo = tmp_path / 'repo'
    key_hex = 'b' * 32

    def write(rel, content):
        path = repo / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding='utf-8')

    def write_sitemap(entries):
        urls = ''.join(
            f'<url><loc>{SITE}{path}</loc><lastmod>{lastmod}</lastmod></url>'
            for path, lastmod in entries
        )
        write(
            'client/web/sitemap.xml',
            '<?xml version="1.0" encoding="UTF-8"?>'
            '<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">'
            f'{urls}</urlset>',
        )

    def git(*args):
        return subprocess.run(
            ['git', '-C', str(repo), *args],
            capture_output=True, text=True, check=True,
        ).stdout.strip()

    def commit(message):
        git('add', '-A')
        git('commit', '-m', message)
        return git('rev-parse', 'HEAD')

    repo.mkdir()
    git('init')
    git('config', 'user.name', 'Test')
    git('config', 'user.email', 'test@example.com')

    write(f'client/web/{key_hex}.txt', key_hex)
    write('tools/indexnow.py', (Path(project_dir) / 'tools' / 'indexnow.py').read_text(encoding='utf-8'))
    write('client/web/site.css', 'body { color: #000; }\n')
    write('client/web/ru/rules/index.html', '<h1>Rules v1</h1>\n')
    write('client/web/en/index.html', '<h1>En v1</h1>\n')
    write('client/resources/html/index.html.in', '<h1>Game v1</h1>\n')
    write('server/src/main.cpp', 'int main() { return 0; }\n')
    write_sitemap([('/', '2026-12-09'), ('/ru/rules/', '2026-12-09'), ('/en/', '2026-12-09')])
    c0 = commit('Initial commit')

    write('server/src/main.cpp', 'int main() { return 1; }\n')
    c1 = commit('Non-web change')
    assert indexnow.changed_urls(c0, c1, repo) == []

    write('client/web/site.css', 'body { color: #111; }\n')
    c2 = commit('CSS-only change')
    assert indexnow.changed_urls(c1, c2, repo) == []

    write('client/web/ru/rules/index.html', '<h1>Rules v2</h1>\n')
    c3 = commit('Update Russian rules HTML')
    assert indexnow.changed_urls(c2, c3, repo) == [f'{SITE}/ru/rules/']

    write_sitemap([('/', '2026-12-09'), ('/ru/rules/', '2026-12-09'), ('/en/', '2026-12-16')])
    c4 = commit('Bump English lastmod')
    assert indexnow.changed_urls(c3, c4, repo) == [f'{SITE}/en/']

    write('client/resources/html/index.html.in', '<h1>Game v2</h1>\n')
    c5 = commit('Update game shell page')
    assert indexnow.changed_urls(c4, c5, repo) == [f'{SITE}/']

    write('client/web/ua/index.html', '<h1>Ua v1</h1>\n')
    (repo / 'client' / 'web' / 'en' / 'index.html').unlink()
    write_sitemap([('/', '2026-12-09'), ('/ru/rules/', '2026-12-09'), ('/ua/', '2026-12-16')])
    c6 = commit('Add Ukrainian landing and remove English')
    assert indexnow.changed_urls(c5, c6, repo) == [f'{SITE}/ua/', f'{SITE}/en/']

    assert indexnow.changed_urls(c6, c6, repo) == []
    assert indexnow.changed_urls('0' * 40, c6, repo) == [f'{SITE}/', f'{SITE}/ru/rules/', f'{SITE}/ua/']

    dry = subprocess.run(
        [sys.executable, str(repo / 'tools' / 'indexnow.py'), '--since', c2, '--to', c3, '--dry-run'],
        capture_output=True, text=True, check=True,
    )
    assert 'dry run: 1 pages would be sent' in dry.stdout
    assert f'{SITE}/ru/rules/' in dry.stdout

    none = subprocess.run(
        [sys.executable, str(repo / 'tools' / 'indexnow.py'), '--since', c0, '--to', c1, '--dry-run'],
        capture_output=True, text=True, check=True,
    )
    assert '0 pages changed' in none.stdout


def test_indexnow_submit_and_errors(project_dir, tmp_path, monkeypatch, capsys):
    indexnow = _load_indexnow(project_dir)
    key_hex = 'c' * 32
    web_dir = tmp_path / 'client' / 'web'
    web_dir.mkdir(parents=True)
    (web_dir / f'{key_hex}.txt').write_text(key_hex, encoding='utf-8')
    (web_dir / 'sitemap.xml').write_text(
        '<?xml version="1.0" encoding="UTF-8"?>'
        '<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">'
        f'<url><loc>{SITE}/</loc></url>'
        '</urlset>',
        encoding='utf-8',
    )
    monkeypatch.setattr(indexnow, 'ROOT', tmp_path)

    captured = {}

    class FakeResponse:
        status = 200

        def __enter__(self):
            return self

        def __exit__(self, *args):
            return False

    def fake_ok(request, timeout=0):
        captured['url'] = request.full_url
        captured['content_type'] = request.get_header('Content-type')
        captured['body'] = json.loads(request.data.decode('utf-8'))
        captured['timeout'] = timeout
        return FakeResponse()

    monkeypatch.setattr(indexnow.urllib.request, 'urlopen', fake_ok)
    indexnow.main(['/ru/'])
    out = capsys.readouterr().out
    assert '200: 1 pages sent' in out
    assert captured['url'] == 'https://api.indexnow.org/indexnow'
    assert captured['content_type'] == 'application/json; charset=utf-8'
    assert captured['body'] == {
        'host': 'preferans.pro',
        'key': key_hex,
        'keyLocation': f'{SITE}/{key_hex}.txt',
        'urlList': [f'{SITE}/ru/'],
    }

    def fake_http_error(request, timeout=0):
        raise urllib.error.HTTPError(
            request.full_url, 422, 'Unprocessable Entity', {}, io.BytesIO(b'bad host'),
        )

    monkeypatch.setattr(indexnow.urllib.request, 'urlopen', fake_http_error)
    with pytest.raises(SystemExit) as http_exc:
        indexnow.main(['/ru/'])
    assert '422 Unprocessable Entity: bad host' in str(http_exc.value)

    def fake_url_error(request, timeout=0):
        raise urllib.error.URLError('timed out')

    monkeypatch.setattr(indexnow.urllib.request, 'urlopen', fake_url_error)
    with pytest.raises(SystemExit) as url_exc:
        indexnow.main(['/ru/'])
    assert 'IndexNow request failed: timed out' in str(url_exc.value)


def test_deploy_notify_indexnow(project_dir, tmp_path):
    deploy_sh = Path(project_dir) / 'scripts' / 'deploy.sh'
    stub = tmp_path / 'tools' / 'indexnow.py'
    stub.parent.mkdir(parents=True)
    stub.write_text(
        'import json, os, pathlib, sys\n'
        'pathlib.Path(os.environ["STUB_LOG"]).write_text(json.dumps(sys.argv[1:]))\n'
        'sys.exit(int(os.environ.get("STUB_RC", "0")))\n',
        encoding='utf-8',
    )

    def run_notify(domain, prev, cur, rc=0):
        log_file = tmp_path / 'argv.json'
        log_file.unlink(missing_ok=True)
        env = {**os.environ, 'STUB_LOG': str(log_file), 'STUB_RC': str(rc)}
        res = subprocess.run(
            [
                'bash', '-euo', 'pipefail', '-c',
                'source "$1"; domain=$2; notify_indexnow "$3" "$4" "$5"',
                '_', str(deploy_sh), domain, str(tmp_path), prev, cur,
            ],
            env=env, capture_output=True, text=True, check=True,
        )
        logged = json.loads(log_file.read_text(encoding='utf-8')) if log_file.exists() else None
        return res, logged

    prev_sha = '1' * 40
    cur_sha = '2' * 40

    _, logged = run_notify('staging.example.com', prev_sha, cur_sha)
    assert logged is None

    _, logged = run_notify('preferans.pro', prev_sha, cur_sha)
    assert logged == ['--since', prev_sha, '--to', cur_sha]

    _, logged = run_notify('preferans.pro', '', cur_sha)
    assert logged == []

    res, logged = run_notify('preferans.pro', prev_sha, cur_sha, rc=1)
    assert logged == ['--since', prev_sha, '--to', cur_sha]
    assert 'Warning: IndexNow notification failed' in res.stderr
