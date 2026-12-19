// Run with node tests/test_game_page.js. Exercises the link and language script of the game's page
// (client/resources/html/index.html.in), not a copy of it, against fake browser objects.
const assert = require('node:assert/strict');
const fs = require('node:fs');

const html = fs.readFileSync('client/resources/html/index.html.in', 'utf8');
const start = html.indexOf('var linkParams');
const marker = 'applyLoadingLanguage();\n';
const end = html.indexOf(marker, start);
assert(start >= 0 && end > start, 'the script of the page changed: update the slice of this test');
const code = html.slice(start, end + marker.length - 1);
// The arguments the page starts the client with, built from the variables the slice computes
const argumentsStart = html.indexOf('arguments: [', end);
const argumentsEnd = html.indexOf(',\n      };', argumentsStart);
assert(argumentsStart >= 0 && argumentsEnd > argumentsStart, 'Module.arguments of the page changed: update this test');
const argumentsExpression = html.slice(argumentsStart + 'arguments: '.length, argumentsEnd);
const run = new Function('window', 'document', 'history', 'localStorage', 'navigator',
    'var updateCardWait = function () {}; // defined later in the page, not needed here\n' + code
    + `\nreturn {linkParams, language, explicitLanguage, signUp, languageCode,
        moduleArguments: ${argumentsExpression}};`);

const RU_TITLE = 'ПРЕФЕРАНС · Играть онлайн бесплатно | Preferans Pro';
const EN_TITLE = 'PREFERANS · Play online for free | Preferans Pro';
const UK_TITLE = 'ПРЕФЕРАНС · Грати онлайн безкоштовно | Preferans Pro';
const staticTitle = html.match(/<title>([^<]+)<\/title>/)?.[1];
assert.equal(staticTitle, RU_TITLE);
const client = fs.readFileSync('client/src/client.cpp', 'utf8');
// Raylib writes the window title while constructing Context, before the first frame can restore it.
assert.match(client, /r::Window window\{windowWidth, windowHeight, emscripten_get_window_title\(\)\}/);
const titleBridge = client.match(/EM_ASM\(\{\s*(window\.prefSetPageTitle\(UTF8ToString\(\$0\)\);)\s*\},\s*ctx\(\)\.settingsMenu\.loadedLang\.c_str\(\)\);/);
assert(titleBridge, 'the language settings must update the page title');
const setClientTitle = new Function('window', 'UTF8ToString', '$0', titleBridge[1]);
const DESCRIPTION = 'The description of the page';

function load({url, storage = {}, languages = ['en-US']}) {
    const parsed = new URL(url, 'https://preferans.pro');
    const replaced = [];
    const elements = {};
    const element = id => (elements[id] ??= {
        id, lang: undefined, textContent: 'ru:' + id, href: '', hreflang: '', attrs: {},
        setAttribute(name, value) { this.attrs[name] = value; },
        querySelector() { return (this.title ??= {textContent: 'ПРЕФЕРАНС'}); },
    });
    const meta = {content: DESCRIPTION, attrs: {}, setAttribute(name, value) { this.attrs[name] = value; }};
    const metaQueries = [];
    const document = {
        title: staticTitle,
        documentElement: {lang: 'ru'},
        body: {classList: {added: [], add(name) { this.added.push(name); }}},
        getElementById: element,
        querySelector(selector) { metaQueries.push(selector); return meta; },
    };
    const saved = new Map(Object.entries(storage));
    const localStorage = {
        getItem: key => (saved.has(key) ? saved.get(key) : null),
        setItem: (key, value) => { saved.set(key, value); },
    };
    const window = {location: {hash: parsed.hash, search: parsed.search, pathname: parsed.pathname}};
    const history = {replaceState: (_state, _title, address) => replaced.push(address)};
    const result = run(window, document, history, localStorage, {languages});
    // Whatever the script did to the description, by any way it could
    assert.equal(meta.content, DESCRIPTION, url);
    assert.deepEqual(meta.attrs, {}, url);
    assert.deepEqual(metaQueries.filter(selector => /description/.test(selector)), [], url);
    return {...result, replaced, saved, elements, document, window};
}

const aboutUntouched = elements => {
    for (const id of ['about-title', 'about-text', 'about-overview', 'about-rules', 'about-other-1', 'about-other-2']) {
        const el = elements[id];
        if (!el) continue;
        assert.equal(el.textContent, 'ru:' + id, id);
        assert.equal(el.href, '', id);
        assert.equal(el.hreflang, '', id);
    }
};

const cases = {
    'the game title survives initialization, the first frame and a reload in every language'() {
        for (const [language, title] of [['english', EN_TITLE], ['ukrainian', UK_TITLE], ['russian', RU_TITLE]]) {
            const first = load({url: `/#lang=${language}`});
            assert.equal(first.document.title, title);
            // InitWindow uses the current document title, not the old hard-coded "Preferans".
            const windowTitle = first.document.title;
            first.document.title = windowTitle;
            assert.equal(first.document.title, title);
            first.window.prefHideLoadingScreen();
            assert.equal(first.document.title, title);
            const reloaded = load({url: '/', storage: Object.fromEntries(first.saved)});
            assert.equal(reloaded.document.title, title);
            reloaded.window.prefHideLoadingScreen();
            assert.equal(reloaded.document.title, title);
        }
    },
    'changing the language in the running client updates the title'() {
        const r = load({url: '/#lang=english'});
        for (const [language, title] of [['ukrainian', UK_TITLE], ['russian', RU_TITLE], ['english', EN_TITLE]]) {
            setClientTitle(r.window, value => value, language);
            assert.equal(r.document.title, title);
            r.window.prefHideLoadingScreen();
            assert.equal(r.document.title, title);
            const reloaded = load({url: '/', storage: {preferans_language: language}});
            assert.equal(reloaded.document.title, title);
        }
        r.window.prefSetPageTitle('unknown');
        assert.equal(r.document.title, EN_TITLE);
    },
    'a link with the language and the sign-up in the fragment'() {
        const r = load({url: '/#lang=english&signup', languages: ['uk-UA']});
        assert.equal(r.language, 'english');
        assert.equal(r.explicitLanguage, true);
        assert.equal(r.signUp, true);
        assert.deepEqual(r.replaced, ['/']);
        assert.equal(r.saved.get('preferans_language'), 'english');
        assert.equal(r.document.documentElement.lang, 'en');
        assert.equal(r.document.title, EN_TITLE);
    },
    'an older link with a query keeps what else is in it'() {
        const r = load({url: '/?lang=ukrainian&signup&ref=x'});
        assert.equal(r.language, 'ukrainian');
        assert.equal(r.explicitLanguage, true);
        assert.equal(r.signUp, true);
        assert.deepEqual(r.replaced, ['/?ref=x']);
        assert.equal(r.saved.get('preferans_language'), 'ukrainian');
        assert.equal(r.document.documentElement.lang, 'uk');
        assert.equal(r.document.title, UK_TITLE);
    },
    'a link with the sign-up only'() {
        const r = load({url: '/#signup', languages: ['ru-RU']});
        assert.equal(r.signUp, true);
        assert.equal(r.language, 'russian');
        assert.equal(r.explicitLanguage, false);
        assert.equal(r.saved.size, 0);
        assert.deepEqual(r.replaced, ['/']);
    },
    'a link with a language that is not known'() {
        const r = load({url: '/#lang=fr', languages: ['uk-UA']});
        assert.equal(r.signUp, false);
        assert.equal(r.language, 'ukrainian'); // the browser's
        assert.equal(r.explicitLanguage, false);
        assert.equal(r.saved.size, 0);
        assert.deepEqual(r.replaced, ['/']);
    },
    'other parameters of the fragment are kept (normalized)'() {
        const r = load({url: '/#foo&lang=english'});
        assert.equal(r.language, 'english');
        assert.deepEqual(r.replaced, ['/#foo=']); // URLSearchParams writes a parameter without a value as `foo=`
    },
    'the client is started with the language and the sign-up of a link'() {
        const r = load({url: '/#lang=english&signup'});
        assert(r.moduleArguments.includes('--language=english'));
        assert(r.moduleArguments.includes('--sign-up'));
    },
    'the client is started without the sign-up when the link has none'() {
        const r = load({url: '/', languages: ['uk-UA']});
        assert(r.moduleArguments.includes('--language=ukrainian'));
        assert(!r.moduleArguments.includes('--sign-up'));
    },
    'the title after the loading screen follows the language only when it was chosen'() {
        const browser = load({url: '/', languages: ['en-US']});
        browser.window.prefHideLoadingScreen();
        assert.equal(browser.document.title, RU_TITLE);
        assert.deepEqual(browser.document.body.classList.added, ['game-ready']);
        const chosen = load({url: '/#lang=english'});
        chosen.window.prefHideLoadingScreen();
        assert.equal(chosen.document.title, EN_TITLE);
        const ukrainian = load({url: '/', storage: {preferans_language: 'ukrainian'}});
        ukrainian.window.prefHideLoadingScreen();
        assert.equal(ukrainian.document.title, UK_TITLE);
        assert.deepEqual(chosen.document.body.classList.added, ['game-ready']);
    },
    'the address without a link is left alone'() {
        const r = load({url: '/'});
        assert.deepEqual(r.replaced, []);
        assert.equal(r.signUp, false);
    },
    'the browser language of English'() {
        const r = load({url: '/', languages: ['en-US']});
        assert.equal(r.language, 'english');
        assert.equal(r.explicitLanguage, false);
        assert.equal(r.document.documentElement.lang, 'ru');
        assert.equal(r.document.title, RU_TITLE);
        assert.equal(r.elements['loading-logo'].lang, 'en');
        assert.equal(r.saved.size, 0);
        aboutUntouched(r.elements);
    },
    'the browser language of Ukrainian'() {
        const r = load({url: '/', languages: ['uk-UA']});
        assert.equal(r.language, 'ukrainian');
        assert.equal(r.explicitLanguage, false);
        assert.equal(r.document.documentElement.lang, 'ru');
        assert.equal(r.document.title, RU_TITLE);
        assert.equal(r.elements['loading-logo'].lang, 'uk');
        aboutUntouched(r.elements);
    },
    'the saved English'() {
        const r = load({url: '/', storage: {preferans_language: 'english'}, languages: ['uk-UA']});
        assert.equal(r.language, 'english');
        assert.equal(r.explicitLanguage, true);
        assert.equal(r.document.documentElement.lang, 'en');
        assert.equal(r.elements['about-overview'].href, '/en/');
        assert.equal(r.elements['about-overview'].hreflang, 'en');
        assert.equal(r.elements['about-rules'].href, '/en/rules/');
    },
    'the old name of Russian'() {
        const r = load({url: '/', storage: {preferans_language: 'alternative'}, languages: ['en-US']});
        assert.equal(r.language, 'russian');
        assert.equal(r.explicitLanguage, true);
        assert.equal(r.document.documentElement.lang, 'ru');
        assert.equal(r.document.title, RU_TITLE);
        aboutUntouched(r.elements);
    },
};

let failed = 0;
for (const [name, test] of Object.entries(cases)) {
    try {
        test();
        console.log(`ok - ${name}`);
    } catch (error) {
        failed++;
        console.log(`not ok - ${name}\n${error.stack}`);
    }
}
if (failed) {
    console.log(`${failed} of ${Object.keys(cases).length} failed`);
    process.exit(1);
}
console.log(`${Object.keys(cases).length} passed`);
