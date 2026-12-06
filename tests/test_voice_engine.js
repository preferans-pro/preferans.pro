// Run with node tests/test_voice_engine.js. Exercise the embedded JS, not a copy of it.
const assert = require('node:assert/strict');
const fs = require('node:fs');
// Model a LAN HTTP context: getRandomValues exists, randomUUID does not.
const crypto = {getRandomValues: values => require('node:crypto').webcrypto.getRandomValues(values)};
const source = fs.readFileSync('client/src/client.cpp', 'utf8');
const start = source.indexOf('(function (selfId, micMuted, voiceMuted)');
const end = source.indexOf('})(UTF8ToString($0)', start);
assert(start >= 0 && end > start);
const expression = source.slice(start, end + 2);

const messages = [];
const tracks = [];
const pcs = [];
let permission;
let initialRemoteDescription = null;
let offerBlocked = null;
class Track {
    constructor() { this.kind = 'audio'; this.enabled = true; this.stopped = false; tracks.push(this); }
    stop() { this.stopped = true; }
    clone() { return new Track(); }
}
class Stream {
    constructor(items = [new Track()]) { this.items = items; }
    getTracks() { return this.items; }
    getAudioTracks() { return this.items; }
}
class PC {
    constructor() {
        this.signalingState = 'stable'; this.connectionState = 'new'; this.candidates = [];
        this.remoteDescription = initialRemoteDescription; pcs.push(this);
    }
    addTrack(track) { this.track = track; return {replaceTrack: async () => {}}; }
    async createOffer() { if (offerBlocked) { await offerBlocked; } return {type: 'offer', sdp: 'offer'}; }
    async createAnswer() { return {type: 'answer', sdp: 'answer'}; }
    async setLocalDescription(desc) {
        this.signalingState = desc.type === 'offer' ? 'have-local-offer' : 'stable';
        this.onicecandidate?.({candidate: {toJSON: () => ({candidate: 'ice'})}});
    }
    async setRemoteDescription(desc) {
        if (desc.type === 'answer') { assert.equal(this.signalingState, 'have-local-offer'); }
        else { assert.equal(this.signalingState, 'stable'); }
        this.remoteDescription = desc;
        this.currentRemoteDescription = desc;
        this.signalingState = desc.type === 'offer' ? 'have-remote-offer' : 'stable';
    }
    async addIceCandidate(candidate) { assert(this.remoteDescription); this.candidates.push(candidate); }
    close() { this.connectionState = 'closed'; }
}
const windowMock = {addEventListener() {}, removeEventListener() {}};
const audio = () => ({style: {}, play: async () => {}, remove() {}});
function make(id, micMuted = false, voiceMuted = false) {
    const module = {
        ccall(name, _result, _types, args) {
            if (this.failSignals && name === 'pref_on_audio_signal') { throw new Error('offline'); }
            if (name === 'pref_on_audio_signal') { messages.push({from: id, to: args[0], kind: args[1], data: args[2]}); }
        },
    };
    const factory = new Function('Module', 'window', 'navigator', 'RTCPeerConnection', 'MediaStream', 'Audio',
        'document', 'crypto', 'setTimeout', `return ${expression}`);
    const OwnedPC = class extends PC {
        constructor(...args) { super(...args); this.owner = id; }
    };
    const create = factory(module, windowMock, {mediaDevices: {getUserMedia: () => permission()}},
        OwnedPC, Stream, audio, {body: {appendChild() {}}}, crypto, () => {});
    return {module, engine: create(id, micMuted, voiceMuted), create};
}
const tick = () => new Promise(resolve => setImmediate(resolve));
async function drain(a, b) {
    for (let i = 0; i < 20; ++i) {
        await tick();
        while (messages.length) {
            const m = messages.shift();
            (m.to === 'a' ? a : b).handleSignal(m.from, m.kind, m.data);
        }
    }
}
async function main() {
    // The settings switch tears down before attempting storage, including a throwing storage backend.
    const switchStart = source.indexOf('if (drawSwitch(voiceRow, GameText::VoiceChat');
    const switchEnd = source.indexOf('menu.voiceChat);', switchStart);
    const switchCode = source.slice(switchStart, switchEnd);
    assert(switchCode.indexOf('teardownAudioEngine();') < switchCode.indexOf('EM_ASM_INT('));
    const storageBody = switchCode.slice(switchCode.indexOf('try {'), switchCode.lastIndexOf('}'));
    const write = new Function('localStorage', 'UTF8ToString', '$0', '$1', storageBody);
    assert.equal(write({setItem() { throw new Error('blocked'); }}, x => x, 'voice', false), 0);
    assert(source.includes('GameText::SettingNotSaved'));
    assert.equal(crypto.randomUUID, undefined);
    const receiveStart = source.indexOf('auto handleAudioSignal(const Message& msg)');
    const pendingStart = source.indexOf('if (!Module.prefAudio) {', receiveStart);
    const pendingEnd = source.indexOf('Module.prefAudio.handleSignal(', pendingStart);
    const receivePending = new Function('Module', 'UTF8ToString', '$0', '$1', '$2',
        source.slice(pendingStart, pendingEnd));
    const pendingModule = {};
    for (let i = 0; i < 300; ++i) { receivePending(pendingModule, x => x, 'peer', 'candidate', '{}'); }
    assert.equal(pendingModule.prefAudioPendingSignals.length, 256);

    // Closing during the permission prompt stops the eventually granted track.
    let grant;
    const pendingPermission = new Promise(resolve => { grant = resolve; });
    permission = () => pendingPermission;
    const pending = make('pending');
    pending.engine.setPeers(['other']);
    pending.engine.close();
    const late = new Stream();
    grant(late);
    await tick();
    assert(late.items[0].stopped);

    // A stalled permission prompt retains at most one worker despite resets.
    let grantBounded;
    const boundedPermission = new Promise(resolve => { grantBounded = resolve; });
    permission = () => boundedPermission;
    const bounded = make('a');
    const before = pcs.length;
    bounded.engine.setPeers(['b']);
    for (let i = 1; i <= 300; ++i) {
        bounded.engine.handleSignal('b', 'ready', JSON.stringify({generation: i.toString(16).padStart(32, '0')}));
    }
    assert.equal(pcs.length - before, 0);
    const boundedStream = new Stream();
    grantBounded(boundedStream);
    for (let i = 0; i < 8; ++i) { await tick(); }
    assert.equal(pcs.length - before, 1);
    bounded.engine.close();
    assert(boundedStream.items[0].stopped);
    messages.length = 0;

    // Resetting while SDP creation is stalled also keeps the same single worker.
    let releaseOffer;
    offerBlocked = new Promise(resolve => { releaseOffer = resolve; });
    permission = () => Promise.resolve(new Stream());
    const stalled = make('a');
    const stalledBefore = pcs.length;
    stalled.engine.setPeers(['b']);
    await tick();
    stalled.engine.handleSignal('b', 'ready', JSON.stringify({generation: 'not-a-generation'}));
    assert.notEqual(pcs.at(-1).connectionState, 'closed');
    for (let i = 1; i <= 300; ++i) {
        stalled.engine.handleSignal('b', 'ready', JSON.stringify({generation: i.toString(16).padStart(32, '0')}));
    }
    assert.equal(pcs.length - stalledBefore, 1);
    offerBlocked = null;
    releaseOffer();
    for (let i = 0; i < 8; ++i) { await tick(); }
    assert.equal(pcs.length - stalledBefore, 2);
    stalled.engine.close();
    messages.length = 0;

    // Pending signals and ICE candidates have independent caps; malformed and oversized signals are ignored.
    let grantQueue;
    const queuePermission = new Promise(resolve => { grantQueue = resolve; });
    permission = () => queuePermission;
    const queued = make('b');
    queued.engine.setPeers(['a']);
    const queueIndex = pcs.length;
    initialRemoteDescription = {type: 'offer'};
    for (let i = 0; i < 400; ++i) {
        queued.engine.handleSignal('a', 'candidate', JSON.stringify({candidate: String(i)}));
    }
    queued.engine.handleSignal('a', 'candidate', JSON.stringify({candidate: 'x'.repeat(65536)}));
    queued.engine.handleSignal('a', 'unknown', '{}');
    grantQueue(new Stream());
    for (let i = 0; i < 20; ++i) { await tick(); }
    initialRemoteDescription = null;
    const queuePc = pcs[queueIndex];
    assert.equal(queuePc.candidates.length, 255);
    queued.engine.handleSignal('a', 'candidate', JSON.stringify({candidate: 'x'.repeat(65536)}));
    await tick();
    assert.equal(queuePc.candidates.length, 255);
    queued.engine.close();

    permission = () => Promise.resolve(new Stream());
    const candidates = make('b');
    candidates.engine.setPeers(['a']);
    await tick();
    const candidatePc = pcs.at(-1);
    for (let i = 0; i < 160; ++i) {
        candidates.engine.handleSignal('a', 'candidate', JSON.stringify({candidate: String(i)}));
    }
    for (let i = 0; i < 8; ++i) { await tick(); }
    candidates.engine.handleSignal('a', 'offer', JSON.stringify({type: 'offer', sdp: 'offer'}));
    for (let i = 0; i < 8; ++i) { await tick(); }
    assert.equal(candidatePc.candidates.length, 128);
    candidates.engine.close();
    messages.length = 0;

    permission = () => Promise.resolve(new Stream());
    const a = make('a');
    const b = make('b');
    const initialIndex = pcs.length;
    a.engine.setMicVolume(0);
    a.engine.setPeerVolume('b', 27);
    a.engine.setPeers(['b']);
    b.engine.setPeers(['a']);
    await drain(a.engine, b.engine);
    const initialLower = pcs.slice(initialIndex).find(pc => pc.owner === 'a' && pc.connectionState !== 'closed');
    const initialHigher = pcs.slice(initialIndex).find(pc => pc.owner === 'b' && pc.connectionState !== 'closed');
    assert.equal(initialLower?.remoteDescription?.type, 'answer');
    assert.equal(initialHigher?.remoteDescription?.type, 'offer');
    assert.equal(initialLower.track.enabled, false);
    a.module.failSignals = true;
    a.engine.close();
    assert.equal(initialLower.connectionState, 'closed');
    assert(pcs.filter(pc => pc.track?.enabled === false).every(pc => pc.connectionState === 'closed'));
    a.module.failSignals = false;
    // The lower ID reconnects without its bye arriving; the higher ID still has its old peer.
    messages.length = 0;
    const lowerReconnectIndex = pcs.length;
    const reconnected = a.create('a', false, false);
    reconnected.setPeers(['b']);
    await drain(reconnected, b.engine);
    const newLower = pcs.slice(lowerReconnectIndex).find(pc => pc.owner === 'a' && pc.connectionState !== 'closed');
    const newHigher = pcs.slice(lowerReconnectIndex).find(pc => pc.owner === 'b' && pc.connectionState !== 'closed');
    assert.equal(initialHigher.connectionState, 'closed');
    assert.equal(newLower?.remoteDescription?.type, 'answer');
    assert.equal(newHigher?.remoteDescription?.type, 'offer');
    reconnected.close();
    b.engine.close();
    messages.length = 0;

    // The higher ID can also reconnect when its shutdown signal was lost.
    const lower = a.create('a', false, false);
    const higher = b.create('b', false, false);
    const higherInitialIndex = pcs.length;
    lower.setPeers(['b']);
    higher.setPeers(['a']);
    await drain(lower, higher);
    const oldLower = pcs.slice(higherInitialIndex).find(pc => pc.owner === 'a' && pc.connectionState !== 'closed');
    const oldHigher = pcs.slice(higherInitialIndex).find(pc => pc.owner === 'b' && pc.connectionState !== 'closed');
    assert.equal(oldLower?.remoteDescription?.type, 'answer');
    assert.equal(oldHigher?.remoteDescription?.type, 'offer');
    b.module.failSignals = true;
    higher.close();
    assert.equal(oldHigher.connectionState, 'closed');
    b.module.failSignals = false;
    messages.length = 0;
    const higherReconnectIndex = pcs.length;
    const higherAgain = b.create('b', false, false);
    higherAgain.setPeers(['a']);
    await drain(lower, higherAgain);
    const replacementLower = pcs.slice(higherReconnectIndex).find(pc => pc.owner === 'a' && pc.connectionState !== 'closed');
    const replacementHigher = pcs.slice(higherReconnectIndex).find(pc => pc.owner === 'b' && pc.connectionState !== 'closed');
    assert.equal(oldLower.connectionState, 'closed');
    assert.equal(replacementLower?.remoteDescription?.type, 'answer');
    assert.equal(replacementHigher?.remoteDescription?.type, 'offer');
    lower.close();
    higherAgain.close();
    messages.length = 0;

    // The same module survives engine replacement, including explicit zero.
    const next = a.create('a', true, true);
    assert.equal(next.getMicVolume(), 0);
    assert.equal(next.getPeerVolume('b'), 27);
    next.setPeers(['b']);
    const nextB = b.create('b', false, false);
    nextB.setPeers(['a']);
    await drain(next, nextB);
    assert(pcs.some(pc => pc.connectionState !== 'closed' && pc.remoteDescription?.type === 'answer'));
    assert.equal(tracks.at(-2).enabled, false);
    next.close();
    nextB.close();
    console.log('voice engine checks passed');
}
main().catch(error => { console.error(error); process.exitCode = 1; });
