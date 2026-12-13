// Run in a fresh browser on the local client's login screen, with the name field focused, e.g.
//   agent-browser eval --stdin < tests/test_text_inputs.js
// Exercise the real WebAssembly editor without a game server or access to the system clipboard.
(async () => {
    const check = (ok, message) => { if (!ok) throw new Error(message); };
    const frames = async () => {
        // A form key such as Tab leaves the rest of the queue for the next field's frame.
        for (let i = 0; i < 3; ++i) await new Promise(requestAnimationFrame);
    };
    const press = (key, modifiers = {}) =>
        !window.dispatchEvent(new KeyboardEvent('keydown', {key, cancelable: true, ...modifiers}));
    const selectAll = () => check(press('a', {ctrlKey: true}), 'Ctrl+A should not select the page');
    const type = text => {
        for (const key of text) window.dispatchEvent(new KeyboardEvent('keypress', {key, charCode: key.codePointAt(0)}));
    };
    const clipboard = (type, text = '') => {
        const event = new ClipboardEvent(type, {cancelable: true, clipboardData: new DataTransfer()});
        if (text) event.clipboardData.setData('text/plain', text);
        window.dispatchEvent(event);
        return event.defaultPrevented ? event.clipboardData.getData('text/plain') : null;
    };
    const selected = expected => check(clipboard('copy') === expected, `expected selection: ${expected}`);

    selectAll();
    type('AБВD');
    press('ArrowLeft');
    press('ArrowLeft', {shiftKey: true});
    press('ArrowLeft', {shiftKey: true});
    selected('БВ'); // copy must see all the keys above, even before a frame
    await frames();
    selected('БВ');
    check(clipboard('cut') === 'БВ', 'cut should return the selected characters');
    check(clipboard('cut') === null, 'cut with no selection should do nothing');
    await frames();
    selectAll();
    selected('AD');

    clipboard('paste', '  12345\r\n67\t890extra  ');
    await frames();
    selectAll();
    selected('1234567890'); // filtered and capped at the name field's byte limit
    press('End');
    press('ArrowLeft', {shiftKey: true});
    clipboard('paste', 'Б');
    selected('0'); // rejected replacement must not erase the selection
    type('Z');
    selectAll();
    selected('123456789Z');
    press('Backspace');
    await frames();
    selectAll();
    selected(null);
    type('abc');
    press('Home');
    press('ArrowRight', {shiftKey: true});
    press('Delete');
    await frames();
    selectAll();
    selected('bc');

    press('Tab');
    type('test');
    selectAll();
    check(clipboard('copy') === null, 'copy must not cross a pending focus change');
    await frames();
    check(clipboard('copy') === null && clipboard('cut') === null, 'passwords must not reach the clipboard');
    press('Delete');
    press('Tab', {shiftKey: true});
    await frames();
    selected(null);
    selectAll();
    selected('bc');
    press('Delete');
    await frames();
    selectAll();
    selected(null);
    return 'Text input shortcuts passed';
})()
