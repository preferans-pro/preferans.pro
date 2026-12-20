// Run with node tests/test_mobile_input.js. Exercises the mobile text input bridge and canvas touch handler of
// client/resources/html/index.html.in, not a copy of them, against fake browser objects.
const assert = require('node:assert/strict');
const fs = require('node:fs');

const html = fs.readFileSync('client/resources/html/index.html.in', 'utf8');

const bridgeStart = html.indexOf('function createMobileInput(');
const bridgeEnd = html.indexOf('var prefMobileInput =', bridgeStart);
assert(bridgeStart >= 0 && bridgeEnd > bridgeStart, 'createMobileInput missing in index.html.in');
const bridgeCode = html.slice(bridgeStart, bridgeEnd);

const canvasStartMarker = 'canvas: (function () {';
const canvasStart = html.indexOf(canvasStartMarker);
const canvasEnd = html.indexOf('        })(),', canvasStart);
assert(canvasStart >= 0 && canvasEnd > canvasStart, 'Module.canvas factory missing in index.html.in');
const canvasExpr = html.slice(canvasStart + 'canvas: '.length, canvasEnd + '        })()'.length);

const buildBridge = new Function(`${bridgeCode}\nreturn createMobileInput;`);
const createMobileInput = buildBridge();

function makeEventTarget() {
    const listeners = new Map();
    return {
        listeners,
        addEventListener(type, fn, capture = false) {
            const key = `${type}:${Boolean(capture)}`;
            if (!listeners.has(key)) listeners.set(key, []);
            listeners.get(key).push(fn);
        },
        dispatchEvent(event) {
            if (!event.target) event.target = this;
            let stoppedImmediate = false;
            event.stopImmediatePropagation = () => { stoppedImmediate = true; };
            event.preventDefault = () => { event.defaultPrevented = true; };
            for (const capture of [true, false]) {
                const key = `${event.type}:${capture}`;
                for (const fn of listeners.get(key) || []) {
                    fn.call(this, event);
                    if (stoppedImmediate) return !event.defaultPrevented;
                }
            }
            return !event.defaultPrevented;
        },
    };
}

function createHarness() {
    const calls = [];
    let touchReturn = 0;
    const mod = {
        calledRun: true,
        _pref_touch_text_field() {},
        _pref_on_pointer_down() {},
        _pref_on_pointer_up() {},
        _pref_on_pointer_cancel() {},
        _pref_on_text_input() {},
        _pref_on_form_key() {},
        _pref_on_mobile_input_focus() {},
        ccall(name, _ret, _types, args) {
            calls.push({name, args: [...args]});
            if (name === 'pref_touch_text_field') return touchReturn;
            return undefined;
        },
    };

    const form = Object.assign(makeEventTarget(), {id: 'pref-mobile-input-form'});
    const input = Object.assign(makeEventTarget(), {
        id: 'pref-mobile-input',
        type: 'text',
        value: '',
        selectionStart: 0,
        selectionEnd: 0,
        selectionDirection: 'forward',
        enterKeyHint: 'done',
        spellcheck: true,
        maxLength: -1,
        attrs: {autocomplete: 'off'},
        style: {},
        focusCalls: [],
        setAttribute(k, v) { this.attrs[k] = String(v); },
        removeAttribute(k) { delete this.attrs[k]; if (k === 'maxlength') this.maxLength = -1; },
        setSelectionRange(start, end, dir = 'forward') {
            this.selectionStart = start;
            this.selectionEnd = end;
            this.selectionDirection = dir;
        },
        focus(opts) {
            this.focusCalls.push(opts);
            doc.activeElement = this;
            this.dispatchEvent({type: 'focus'});
        },
        blur() {
            if (doc.activeElement === this) doc.activeElement = doc.body;
            this.dispatchEvent({type: 'blur'});
        },
    });

    const canvasBase = makeEventTarget();
    const canvasDispatch = canvasBase.dispatchEvent;
    const canvas = Object.assign(canvasBase, {
        id: 'canvas',
        style: {transform: ''},
        baseRect: {left: 0, top: 0, width: 400, height: 800},
        dispatchedMouse: [],
        getBoundingClientRect() {
            const match = /translateY\((-?\d+)px\)/.exec(this.style.transform || '');
            const shiftY = match ? Number(match[1]) : 0;
            return {
                left: this.baseRect.left,
                top: this.baseRect.top + shiftY,
                width: this.baseRect.width,
                height: this.baseRect.height,
            };
        },
        dispatchEvent(event) {
            if (event instanceof FakeMouseEvent) this.dispatchedMouse.push(event);
            return canvasDispatch.call(this, event);
        },
    });

    const doc = Object.assign(makeEventTarget(), {
        body: {id: 'body'},
        activeElement: null,
        getElementById(id) {
            if (id === 'pref-mobile-input-form') return form;
            if (id === 'pref-mobile-input') return input;
            if (id === 'canvas') return canvas;
            return null;
        },
    });
    doc.activeElement = doc.body;

    const visualViewport = Object.assign(makeEventTarget(), {
        height: 800,
        offsetTop: 0,
    });

    const scrolls = [];
    const win = Object.assign(makeEventTarget(), {
        innerWidth: 400,
        innerHeight: 800,
        scrollX: 0,
        scrollY: 0,
        visualViewport,
        scrollTo(x, y) {
            this.scrollX = x;
            this.scrollY = y;
            scrolls.push([x, y]);
        },
    });

    class FakeMouseEvent {
        constructor(type, init) {
            this.type = type;
            Object.assign(this, init);
        }
    }

    const bridge = createMobileInput(win, doc, canvas, () => mod);

    const canvasFactory = new Function(
        'document', 'MouseEvent', 'prefMobileInput', 'setTimeout', 'clearTimeout', 'Module',
        `return ${canvasExpr};`,
    );
    canvasFactory(doc, FakeMouseEvent, bridge, () => 1, () => {}, mod);

    return {
        bridge,
        canvas,
        doc,
        form,
        input,
        mod,
        win,
        visualViewport,
        calls,
        scrolls,
        setTouchReturn(v) { touchReturn = v; },
        clearCalls() { calls.length = 0; },
    };
}

const cases = {
    'tap on editable field focuses synchronously and configures attributes'() {
        const h = createHarness();
        h.setTouchReturn(1);
        h.canvas.dispatchEvent({type: 'touchstart', changedTouches: [{identifier: 1, clientX: 120, clientY: 300}]});
        h.canvas.dispatchEvent({type: 'touchend', changedTouches: [{identifier: 1, clientX: 122, clientY: 301}]});
        assert.deepEqual(h.calls, [
            {name: 'pref_on_pointer_down', args: [120, 300, 400, 800]},
            {name: 'pref_on_pointer_up', args: [122, 301, 400, 800]},
            {name: 'pref_touch_text_field', args: [122, 301, 400, 800]},
        ]);

        h.bridge.focusField('Alex', 4, 4, 'identifier', 'next', 31, 50, 280, 300, 40);
        assert.equal(h.doc.activeElement, h.input);
        assert.equal(h.input.type, 'text');
        assert.equal(h.input.value, 'Alex');
        assert.equal(h.input.selectionStart, 4);
        assert.equal(h.input.selectionEnd, 4);
        assert.equal(h.input.enterKeyHint, 'next');
        assert.equal(h.input.maxLength, 31);
        assert.equal(h.input.attrs.autocomplete, 'off');
        assert.equal(h.input.attrs.autocorrect, 'off');
        assert.equal(h.input.attrs.autocapitalize, 'none');
        assert.equal(h.input.spellcheck, false);
        assert.deepEqual(h.input.focusCalls, [{preventScroll: true}]);
        assert(h.calls.some(c => c.name === 'pref_on_mobile_input_focus' && c.args[0] === 1));
    },

    'drag beyond threshold does not invoke handleCanvasTap'() {
        const h = createHarness();
        h.setTouchReturn(1);
        h.canvas.dispatchEvent({type: 'touchstart', changedTouches: [{identifier: 1, clientX: 100, clientY: 100}]});
        h.canvas.dispatchEvent({type: 'touchmove', changedTouches: [{identifier: 1, clientX: 120, clientY: 100}]});
        h.canvas.dispatchEvent({type: 'touchend', changedTouches: [{identifier: 1, clientX: 120, clientY: 100}]});
        assert.equal(h.calls.filter(c => c.name === 'pref_touch_text_field').length, 0);
    },

    'tap on eye toggle keeps focus while tap outside blurs and wipes value'() {
        const h = createHarness();
        h.bridge.focusField('secret', 6, 6, 'password', 'go', 64, 50, 300, 260, 40);
        assert.equal(h.input.type, 'password');
        h.clearCalls();

        h.setTouchReturn(2);
        h.canvas.dispatchEvent({type: 'touchstart', changedTouches: [{identifier: 2, clientX: 330, clientY: 320}]});
        h.canvas.dispatchEvent({type: 'touchend', changedTouches: [{identifier: 2, clientX: 330, clientY: 320}]});
        assert.equal(h.doc.activeElement, h.input);
        assert.equal(h.input.value, 'secret');

        h.setTouchReturn(0);
        h.canvas.dispatchEvent({type: 'touchstart', changedTouches: [{identifier: 3, clientX: 10, clientY: 10}]});
        h.canvas.dispatchEvent({type: 'touchend', changedTouches: [{identifier: 3, clientX: 10, clientY: 10}]});
        assert.equal(h.doc.activeElement, h.doc.body);
        assert.equal(h.input.value, '');
        assert(h.calls.some(c => c.name === 'pref_on_mobile_input_focus' && c.args[0] === 0));
    },

    'input, composition, selection direction, and deduplication'() {
        const h = createHarness();
        h.bridge.focusField('', 0, 0, 'text', 'send', 256, 20, 400, 300, 40);
        assert.equal(h.input.attrs.autocomplete, 'on');
        assert.equal(h.input.attrs.autocorrect, 'on');
        assert.equal(h.input.attrs.autocapitalize, 'sentences');
        assert.equal(h.input.spellcheck, true);
        h.clearCalls();

        h.input.dispatchEvent({type: 'compositionstart'});
        h.input.value = 'пр';
        h.input.setSelectionRange(2, 2);
        h.input.dispatchEvent({type: 'input', isComposing: true});
        assert.deepEqual(h.calls, [{name: 'pref_on_text_input', args: ['пр', 2, 2, 1]}]);

        // Duplicate report is suppressed
        h.input.dispatchEvent({type: 'input', isComposing: true});
        assert.equal(h.calls.length, 1);

        // syncField with force=false must not overwrite active composition
        h.bridge.syncField('', 0, 0, 'text', 'send', 256, 20, 400, 300, 40, false);
        assert.equal(h.input.value, 'пр');

        h.clearCalls();
        h.input.value = 'привет';
        h.input.setSelectionRange(6, 6);
        h.input.dispatchEvent({type: 'compositionend'});
        assert.deepEqual(h.calls, [{name: 'pref_on_text_input', args: ['привет', 6, 6, 0]}]);

        // Backward selection reports anchor > cursor
        h.clearCalls();
        h.input.setSelectionRange(1, 4, 'backward');
        h.doc.dispatchEvent({type: 'selectionchange'});
        assert.deepEqual(h.calls, [{name: 'pref_on_text_input', args: ['привет', 4, 1, 0]}]);

        // force=true overwrites even during composition (e.g. wipe on send or field switch)
        h.input.dispatchEvent({type: 'compositionstart'});
        h.bridge.syncField('', 0, 0, 'text', 'send', 256, 20, 400, 300, 40, true);
        assert.equal(h.input.value, '');
        assert.equal(h.input.selectionStart, 0);
        assert.equal(h.input.selectionEnd, 0);
    },

    'syncField is a no-op when desktop mode is active (unfocused)'() {
        const h = createHarness();
        h.bridge.syncField('ignored', 0, 7, 'text', 'done', 31, 0, 0, 100, 40, true);
        assert.equal(h.input.value, '');
        assert.equal(h.doc.activeElement, h.doc.body);
    },

    'capture key handling isolates mobileInput from GLFW while preserving desktop keys'() {
        const h = createHarness();
        let glfwSawKey = 0;
        h.win.addEventListener('keydown', () => { glfwSawKey++; }, true);
        h.win.addEventListener('keypress', () => { glfwSawKey++; }, true);

        // Unfocused target (desktop): listener leaves events completely alone
        const desktopEvent = {type: 'keydown', target: h.doc.body, key: 'Backspace', shiftKey: false};
        assert.equal(h.win.dispatchEvent(desktopEvent), true);
        assert.equal(glfwSawKey, 1);

        // Focus mobileInput
        h.bridge.focusField('abc', 3, 3, 'text', 'next', 31, 10, 10, 200, 40);
        h.clearCalls();
        glfwSawKey = 0;

        // Regular key & Backspace: stopImmediatePropagation WITHOUT preventDefault
        const backspace = {type: 'keydown', target: h.input, key: 'Backspace', shiftKey: false};
        assert.equal(h.win.dispatchEvent(backspace), true);
        assert.equal(glfwSawKey, 0);
        const charPress = {type: 'keypress', target: h.input, key: 'a'};
        assert.equal(h.win.dispatchEvent(charPress), true);
        assert.equal(glfwSawKey, 0);

        // Tab / Shift+Tab / ArrowUp / ArrowDown: preventDefault + stopImmediatePropagation + formKey
        const tab = {type: 'keydown', target: h.input, key: 'Tab', shiftKey: false};
        assert.equal(h.win.dispatchEvent(tab), false);
        const shiftTab = {type: 'keydown', target: h.input, key: 'Tab', shiftKey: true};
        assert.equal(h.win.dispatchEvent(shiftTab), false);
        const up = {type: 'keydown', target: h.input, key: 'ArrowUp', shiftKey: false};
        assert.equal(h.win.dispatchEvent(up), false);
        const down = {type: 'keydown', target: h.input, key: 'ArrowDown', shiftKey: false};
        assert.equal(h.win.dispatchEvent(down), false);
        assert.equal(glfwSawKey, 0);

        // Enter while composing or keyCode 229 is NOT intercepted as form Enter
        const composingEnter = {type: 'keydown', target: h.input, key: 'Enter', isComposing: true, keyCode: 13};
        assert.equal(h.win.dispatchEvent(composingEnter), true);
        const android229Enter = {type: 'keydown', target: h.input, key: 'Enter', isComposing: false, keyCode: 229};
        assert.equal(h.win.dispatchEvent(android229Enter), true);

        // Real Enter flushes pending value and emits Enter
        h.input.value = 'abcd';
        h.input.setSelectionRange(4, 4);
        const enter = {type: 'keydown', target: h.input, key: 'Enter', isComposing: false, keyCode: 13};
        assert.equal(h.win.dispatchEvent(enter), false);
        assert.deepEqual(h.calls, [
            {name: 'pref_on_form_key', args: [0]},
            {name: 'pref_on_form_key', args: [1]},
            {name: 'pref_on_form_key', args: [2]},
            {name: 'pref_on_form_key', args: [3]},
            {name: 'pref_on_text_input', args: ['abcd', 4, 4, 0]},
            {name: 'pref_on_form_key', args: [4]},
        ]);

        // Escape blurs and lets GLFW see Escape
        const esc = {type: 'keydown', target: h.input, key: 'Escape'};
        assert.equal(h.win.dispatchEvent(esc), true);
        assert.equal(h.doc.activeElement, h.doc.body);
        assert.equal(glfwSawKey, 1);
    },

    'form submit flushes value and sends Enter'() {
        const h = createHarness();
        h.bridge.focusField('hi', 2, 2, 'text', 'send', 256, 10, 10, 200, 40);
        h.clearCalls();
        h.input.value = 'hi!';
        h.input.setSelectionRange(3, 3);
        const ok = h.form.dispatchEvent({type: 'submit'});
        assert.equal(ok, false);
        assert.deepEqual(h.calls, [
            {name: 'pref_on_text_input', args: ['hi!', 3, 3, 0]},
            {name: 'pref_on_form_key', args: [4]},
        ]);
    },

    'copy and cut blocked on password fields only'() {
        const h = createHarness();
        h.bridge.focusField('secret', 0, 6, 'password', 'done', 64, 10, 10, 200, 40);
        assert.equal(h.input.dispatchEvent({type: 'copy'}), false);
        assert.equal(h.input.dispatchEvent({type: 'cut'}), false);

        h.bridge.focusField('hello', 0, 5, 'text', 'done', 64, 10, 10, 200, 40);
        assert.equal(h.input.dispatchEvent({type: 'copy'}), true);
        assert.equal(h.input.dispatchEvent({type: 'cut'}), true);
    },

    'visualViewport shrink shifts canvas above keyboard without clipping top and restores on blur'() {
        const h = createHarness();
        // Field at top=600..650; keyboard shrinks visualViewport to height=420 (bottom=420).
        // Desired shift = 650 + 12 - 420 = 242; maxShift = 600 - 12 = 588 -> shift = 242.
        h.bridge.focusField('', 0, 0, 'text', 'send', 256, 40, 600, 300, 50);
        h.visualViewport.height = 420;
        h.visualViewport.dispatchEvent({type: 'resize'});
        assert.equal(h.canvas.style.transform, 'translateY(-242px)');

        // Feedback stability across next frame syncField while shifted
        h.bridge.syncField('', 0, 0, 'text', 'send', 256, 40, 600, 300, 50, false);
        assert.equal(h.canvas.style.transform, 'translateY(-242px)');

        // Keyboard grows back -> transform cleared
        h.visualViewport.height = 800;
        h.visualViewport.dispatchEvent({type: 'resize'});
        assert.equal(h.canvas.style.transform, '');

        // Very short viewport clamps shift so field top stays >= visibleTop + 12
        h.visualViewport.height = 200;
        h.visualViewport.dispatchEvent({type: 'resize'});
        // desired = 650 + 12 - 200 = 462 <= 588; now test field near top (top=80, height=50, bottom=130)
        h.bridge.syncField('', 0, 0, 'text', 'send', 256, 40, 80, 300, 50, false);
        // visualViewport height=100 -> desired = 130 + 12 - 100 = 42; maxShift = 80 - 12 = 68 -> 42
        h.visualViewport.height = 100;
        h.visualViewport.dispatchEvent({type: 'resize'});
        assert.equal(h.canvas.style.transform, 'translateY(-42px)');
        // Even tighter viewport: height=60 -> desired = 82, clamped to maxShift = 68
        h.visualViewport.height = 60;
        h.visualViewport.dispatchEvent({type: 'resize'});
        assert.equal(h.canvas.style.transform, 'translateY(-68px)');

        // Deactivate restores transform and clears value
        h.input.value = 'draft';
        h.bridge.deactivate();
        assert.equal(h.canvas.style.transform, '');
        assert.equal(h.doc.activeElement, h.doc.body);
        assert.equal(h.input.value, '');
    },

    'Android dismissed keyboard re-tap blurs and refocuses under reopening guard without wiping'() {
        const h = createHarness();
        h.bridge.focusField('keepme', 6, 6, 'text', 'done', 31, 40, 200, 300, 40);
        // VisualViewport is still full height (keyboard dismissed via system back without firing input blur)
        assert.equal(h.visualViewport.height, 800);
        h.clearCalls();
        h.input.focusCalls.length = 0;

        h.bridge.focusField('keepme', 6, 6, 'text', 'done', 31, 40, 200, 300, 40);
        assert.equal(h.doc.activeElement, h.input);
        assert.equal(h.input.value, 'keepme');
        assert.deepEqual(h.input.focusCalls, [{preventScroll: true}]);
        assert.equal(h.calls.filter(c => c.name === 'pref_on_mobile_input_focus').length, 0);
    },

    'touch and native mouse report down and up while ignoring synthetic, secondary, and non-left events'() {
        const h = createHarness();

        // Touch reports down and up once each; synthetic mouse events emitted by onTouch must not re-enter hooks.
        h.canvas.dispatchEvent({type: 'touchstart', changedTouches: [{identifier: 10, clientX: 50, clientY: 60}]});
        h.canvas.dispatchEvent({type: 'touchstart', changedTouches: [{identifier: 11, clientX: 70, clientY: 80}]});
        h.canvas.dispatchEvent({type: 'touchend', changedTouches: [{identifier: 11, clientX: 70, clientY: 80}]});
        h.canvas.dispatchEvent({type: 'touchend', changedTouches: [{identifier: 10, clientX: 55, clientY: 62}]});
        assert.deepEqual(
            h.calls.filter(c => c.name.startsWith('pref_on_pointer_')),
            [
                {name: 'pref_on_pointer_down', args: [50, 60, 400, 800]},
                {name: 'pref_on_pointer_up', args: [55, 62, 400, 800]},
            ],
        );

        h.clearCalls();
        // Right and middle clicks are ignored; native left mouse down/up report coordinates.
        h.canvas.dispatchEvent({type: 'mousedown', button: 2, clientX: 10, clientY: 20});
        h.canvas.dispatchEvent({type: 'mouseup', button: 2, clientX: 10, clientY: 20});
        h.canvas.dispatchEvent({type: 'mousedown', button: 1, clientX: 10, clientY: 20});
        h.canvas.dispatchEvent({type: 'mouseup', button: 1, clientX: 10, clientY: 20});
        h.canvas.dispatchEvent({type: 'mousedown', button: 0, clientX: 15, clientY: 25});
        h.canvas.dispatchEvent({type: 'mouseup', button: 0, clientX: 18, clientY: 29});
        assert.deepEqual(
            h.calls.filter(c => c.name.startsWith('pref_on_pointer_')),
            [
                {name: 'pref_on_pointer_down', args: [15, 25, 400, 800]},
                {name: 'pref_on_pointer_up', args: [18, 29, 400, 800]},
            ],
        );
    },

    'touchcancel notifies cancel instead of up or tap and releases synthetic mouse off-canvas'() {
        const h = createHarness();
        h.setTouchReturn(1);

        // Matching touchcancel
        h.canvas.dispatchEvent({type: 'touchstart', changedTouches: [{identifier: 30, clientX: 120, clientY: 300}]});
        h.canvas.dispatchedMouse.length = 0;
        h.canvas.dispatchEvent({type: 'touchcancel', changedTouches: [{identifier: 30, clientX: 120, clientY: 300}]});
        assert.deepEqual(h.calls, [
            {name: 'pref_on_pointer_down', args: [120, 300, 400, 800]},
            {name: 'pref_on_pointer_cancel', args: []},
        ]);
        assert.deepEqual(
            h.canvas.dispatchedMouse.map(e => ({type: e.type, clientX: e.clientX, clientY: e.clientY, buttons: e.buttons})),
            [
                {type: 'mousemove', clientX: -1, clientY: -1, buttons: 0},
                {type: 'mouseup', clientX: -1, clientY: -1, buttons: 0},
            ],
        );

        // Fallback touchcancel when active touch is absent from changedTouches
        h.clearCalls();
        h.canvas.dispatchEvent({type: 'touchstart', changedTouches: [{identifier: 31, clientX: 80, clientY: 90}]});
        h.canvas.dispatchedMouse.length = 0;
        h.canvas.dispatchEvent({type: 'touchcancel', changedTouches: [{identifier: 99, clientX: 10, clientY: 10}]});
        assert.deepEqual(h.calls, [
            {name: 'pref_on_pointer_down', args: [80, 90, 400, 800]},
            {name: 'pref_on_pointer_cancel', args: []},
        ]);
        assert.deepEqual(
            h.canvas.dispatchedMouse.map(e => ({type: e.type, clientX: e.clientX, clientY: e.clientY, buttons: e.buttons})),
            [
                {type: 'mousemove', clientX: -1, clientY: -1, buttons: 0},
                {type: 'mouseup', clientX: -1, clientY: -1, buttons: 0},
            ],
        );
    },

    'pointer coordinates account for canvas shift and ignore events before module run'() {
        const h = createHarness();

        h.canvas.style.transform = 'translateY(-40px)';
        h.canvas.dispatchEvent({type: 'touchstart', changedTouches: [{identifier: 20, clientX: 50, clientY: 60}]});
        h.canvas.dispatchEvent({type: 'touchend', changedTouches: [{identifier: 20, clientX: 52, clientY: 64}]});
        h.canvas.dispatchEvent({type: 'mousedown', button: 0, clientX: 90, clientY: 100});
        h.canvas.dispatchEvent({type: 'mouseup', button: 0, clientX: 95, clientY: 105});
        assert.deepEqual(
            h.calls.filter(c => c.name.startsWith('pref_on_pointer_')),
            [
                {name: 'pref_on_pointer_down', args: [50, 100, 400, 800]},
                {name: 'pref_on_pointer_up', args: [52, 104, 400, 800]},
                {name: 'pref_on_pointer_down', args: [90, 140, 400, 800]},
                {name: 'pref_on_pointer_up', args: [95, 145, 400, 800]},
            ],
        );

        h.clearCalls();
        h.mod.calledRun = false;
        h.canvas.dispatchEvent({type: 'touchstart', changedTouches: [{identifier: 21, clientX: 50, clientY: 60}]});
        h.canvas.dispatchEvent({type: 'touchcancel', changedTouches: [{identifier: 21, clientX: 50, clientY: 60}]});
        h.canvas.dispatchEvent({type: 'mousedown', button: 0, clientX: 90, clientY: 100});
        h.canvas.dispatchEvent({type: 'mouseup', button: 0, clientX: 95, clientY: 105});
        assert.deepEqual(h.calls.filter(c => c.name.startsWith('pref_on_pointer_')), []);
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
