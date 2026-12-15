/* Runs the real applet.js in node: the desktop around it is stubbed, time is
 * simulated, and a model of victus-backend answers at the other end of the
 * socket. No hardware, no Cinnamon, no real socket.
 *
 *     node applet_test.js [path/to/applet.js]
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
'use strict';
const assert = require('assert');
const fs = require('fs');
const path = require('path');

const APPLET = process.argv[2] || path.join(__dirname, '../victus-control@hjlabs.in/applet.js');
const GAP = 10000;

// ---- time --------------------------------------------------------------------

let now, timers, lastTimer;

const settle = async () => {
    for (let i = 0; i < 300; i++)
        await new Promise(resolve => setImmediate(resolve));
};

function addTimer(delay, callback, repeat) {
    timers.set(++lastTimer, { at: now + delay, delay, callback, repeat });
    return lastTimer;
}

async function advance(ms) {
    let end = now + ms;
    await settle();
    for (;;) {
        let next = [...timers].filter(([, t]) => t.at <= end).sort((a, b) => a[1].at - b[1].at)[0];
        if (!next)
            break;
        let [id, timer] = next;
        now = timer.at;
        if (timer.callback() && timers.has(id))
            timer.at = now + timer.delay;
        else
            timers.delete(id);
        await settle();
    }
    now = end;
}

// ---- the backend -------------------------------------------------------------

/* The rules of backend/src/fan.cpp that matter to a client. `old` is a backend
 * from before the two-fan commands. */
class Daemon {
    constructor(state) {
        Object.assign(this, { old: false, running: true, mode: 'MANUAL', fans: [2000, 2000], target: 2000,
            generation: 0, request: 0, accepted: [0, 0], fan1At: -GAP, result: 'OK', brightness: 255, effect: 'RAINBOW 50',
            keyboard: 'SINGLE_ZONE', log: [], holds: {}, fails: {}, mangle: {} }, state);
    }

    sets() {
        return this.log.filter(line => line.startsWith('SET_'));
    }

    // Answers to commands that start like this wait until release().
    hold(prefix) {
        this.holds[prefix] = new Promise(resolve => { this.release = () => { delete this.holds[prefix]; resolve(); }; });
    }

    async fan2(rpm, generation, request, take) {
        while (generation === this.generation && now < this.fan1At + GAP)
            await new Promise(resolve => addTimer(this.fan1At + GAP - now, resolve));
        if (this.mode !== 'MANUAL' || generation !== this.generation)
            return 'ERROR: Manual fan mode is no longer active';
        if (request < this.accepted[1])
            return 'ERROR: Replaced by a newer fan speed';
        if (this.fails.fan2)
            return 'ERROR: Failed to set fan speed';
        this.accepted[1] = request;
        this.fans[1] = rpm;
        return 'OK';
    }

    fan1(rpm) {
        if (this.mode !== 'MANUAL')
            return 'ERROR: Manual fan mode is no longer active';
        if (this.fails.fan1)
            return 'ERROR: Failed to set fan speed';
        this.fans[0] = this.target = rpm;
        this.fan1At = now;
        return 'OK';
    }

    pair(fan1, fan2, fresh) {
        let request = ++this.request, generation = this.generation;
        this.result = this.fan1(fan1);
        if (this.result !== 'OK')
            return this.result;
        this.accepted[1] = request;
        this.result = 'PENDING';
        this.fan2(fan2, generation, request).then(result => {
            if (result === 'ERROR: Failed to set fan speed' && fresh)
                this.setMode('AUTO');
            this.result = /no longer|Replaced/.test(result) ? 'CANCELLED' : result;
        });
        return 'OK';
    }

    setMode(mode) {
        if (!(mode === 'MANUAL' && this.mode === 'MANUAL'))
            this.generation++;
        if (mode !== this.mode)
            this.target = null;
        this.mode = mode;
        return 'OK';
    }

    answer(line) {
        let [command, ...args] = line.split(' ');
        for (let prefix in this.fails) {
            if (line.startsWith(prefix))
                return this.fails[prefix];
        }
        switch (command) {
        case 'SET_FAN_MODE': {
            if (args.length === 3 && !this.old)
                return this.setMode(args[0]) && this.pair(+args[1], +args[2], true);
            return args.length > 1 ? 'ERROR: Invalid fan mode: ' + args.join('_') : this.setMode(args[0]);
        }
        case 'SET_FAN_SPEEDS': return this.old ? 'ERROR: Unknown command' : this.pair(+args[0], +args[1], false);
        case 'GET_FAN_SPEEDS_RESULT': return this.old ? 'ERROR: Unknown command' : this.result;
        case 'SET_FAN_SPEED': return args[0] === '1' ? this.fan1(+args[1]) : this.fan2(+args[1], this.generation, ++this.request);
        case 'GET_FAN_SPEED': return String(this.fans[args[0] - 1]);
        case 'GET_FAN_MAX_SPEED': return ['5800', '6100'][args[0] - 1];
        case 'GET_FAN_MODE': return this.mode;
        case 'GET_FAN_TARGET_SUPPORT': return 'SUPPORTED';
        case 'GET_MANUAL_FAN_TARGET': return this.mode === 'MANUAL' && this.target ? String(this.target) : 'ERROR: No active manual target';
        case 'GET_CPU_TEMP': case 'GET_GPU_TEMP': return '50';
        case 'GET_KEYBOARD_TYPE': return this.keyboard;
        case 'GET_KEYBOARD_COLOR': return '255 0 0';
        case 'GET_KBD_BRIGHTNESS': return String(this.brightness);
        case 'SET_KBD_BRIGHTNESS': this.brightness = +args[0]; return 'OK';
        case 'GET_KBD_EFFECT': return this.effect;
        case 'SET_KBD_EFFECT': this.effect = args.join(' '); return 'OK';
        }
        return 'ERROR: Unknown command';
    }

    // The bytes that come back for one command, and whether that was the last.
    async exchange(line) {
        this.log.push(line);
        let reply = await this.answer(line);
        for (let prefix in this.holds) {
            if (line.startsWith(prefix))
                await this.holds[prefix];
        }
        for (let prefix in this.mangle) {
            if (line.startsWith(prefix))
                return this.mangle[prefix](reply);
        }
        return { bytes: frame(reply) };
    }
}

function frame(text) {
    let bytes = Buffer.from('\0\0\0\0' + text);
    bytes.writeUInt32LE(text.length, 0);
    return bytes;
}

// ---- the desktop -------------------------------------------------------------

// Takes any property and any call, and remembers what was set.
class Stub {
    constructor(properties) {
        Object.assign(this, { signals: {}, text: '' }, properties);
        return new Proxy(this, { get: (target, name) => {
            if (['actor', 'box', 'clutter_text', 'label'].includes(name) && !(name in target))
                target[name] = new Stub();
            return name in target || typeof name === 'symbol' || name === 'then' ? target[name] : () => new Stub();
        } });
    }
    connect(signal, callback) { this.signals[signal] = callback; }
    emit(signal, ...args) { this.signals[signal](this, ...args); }
    has_style_class_name(name) { return (this.style_class || '').split(' ').includes(name); }
    setValue(value) { this.value = value; }
    setToggleState(on) { this.state = on; }
}

const anything = extra => new Proxy(extra || {}, { get: (target, name) => name in target ? target[name] : Stub });

function load(daemon) {
    class Connection {
        constructor() { this.input = Buffer.alloc(0); this.output = Buffer.alloc(0); this.open = true; }
        close() { this.open = false; }
        get_output_stream() {
            return { write_bytes_async: (bytes, priority, cancel, callback) => {
                let part = bytes.slice(0, 3);   // a short write
                setImmediate(() => callback({ write_bytes_finish: () => {
                    if (!daemon.running || this.lost)
                        throw new Error('Broken pipe');
                    this.output = Buffer.concat([this.output, part]);
                    if (this.output.length >= 4 && this.output.length >= 4 + this.output.readUInt32LE(0)) {
                        let line = this.output.subarray(4).toString();
                        this.output = Buffer.alloc(0);
                        daemon.exchange(line).then(reply => {
                            this.input = Buffer.concat([this.input, reply.bytes]);
                            this.lost = !!reply.close;
                            if (this.waiting)
                                this.waiting();
                        });
                    }
                    return part.length;
                } }));
            } };
        }
        get_input_stream() {
            return { read_bytes_async: (length, priority, cancel, callback) => {
                let give = () => {
                    if (!this.input.length && !this.lost)
                        return;
                    this.waiting = null;
                    let part = this.input.subarray(0, Math.min(length, 3));   // fragments
                    this.input = this.input.subarray(part.length);
                    setImmediate(() => callback({ read_bytes_finish: () => ({ get_data: () => new Uint8Array(part) }) }));
                };
                this.waiting = give;
                give();
            } };
        }
    }

    const GLib = {
        PRIORITY_DEFAULT: 0, PRIORITY_LOW: 1, SOURCE_REMOVE: false, SOURCE_CONTINUE: true,
        timeout_add: (priority, ms, callback) => addTimer(ms, callback),
        timeout_add_seconds: (priority, seconds, callback) => addTimer(seconds * 1000, callback),
        source_remove: id => timers.delete(id),
        get_monotonic_time: () => now * 1000,
        get_user_name: () => 'user',
        Bytes: { new: bytes => Buffer.from(bytes) },
    };
    const Gio = {
        IOErrorEnum: { PERMISSION_DENIED: 1, TIMED_OUT: 2 },
        UnixSocketAddress: Stub,
        SocketClient: class {
            connect_async(address, cancel, callback) {
                setImmediate(() => callback({ connect_finish: () => {
                    if (!daemon.running)
                        throw new Error('Connection refused');
                    return new Connection();
                } }));
            }
        },
    };
    const imports = {
        cairo: anything(), misc: { util: {} },
        gi: { Atk: anything({ Role: {}, StateType: {} }), Clutter: anything(), Gio, GLib,
            Pango: { EllipsizeMode: {}, WrapMode: {} },
            St: anything({ Align: {}, IconType: {} }) },
        ui: {
            applet: anything({ AllowedLayout: {}, TextIconApplet: class {
                _init() {}
                setAllowedLayout() {} set_applet_icon_symbolic_name() {} set_applet_label() {} set_applet_tooltip() {}
            } }),
            main: { notify: (title, text) => daemon.notices.push(text) },
            popupMenu: anything({ PopupSliderMenuItem: class extends Stub {
                constructor() { super({ _slider: new Stub(), _dragging: false }); }
            }, PopupSwitchMenuItem: class extends Stub {
                constructor() { super(); }
            }, PopupBaseMenuItem: class extends Stub {
                constructor() { super(); }
            } }),
            settings: anything(), tooltips: anything(),
        },
    };
    daemon.notices = [];
    let source = fs.readFileSync(APPLET, 'utf8') + '\nreturn VictusApplet;';
    let VictusApplet = new Function('imports', 'global', source)(imports, { logError: () => {}, ui_scale: 1 });
    let applet = new VictusApplet();
    applet._init({}, 0, 40, 1);
    return applet;
}

// An applet with its menu open and everything read once.
async function start(state) {
    now = 0;
    timers = new Map();
    lastTimer = 0;
    let daemon = new Daemon(state);
    let applet = load(daemon);
    await settle();
    applet.menu.emit('open-state-changed', true);
    await advance(2100);
    daemon.log.length = 0;
    return { applet, daemon };
}

const move = (slider, position) => slider.row.emit('value-changed', position);
const speed = (applet, step) => move(applet._fanSlider, step / 7);
// What another program sends, on a connection of its own.
const other = (daemon, line) => daemon.answer(line);

// ---- the sequences -----------------------------------------------------------

const tests = {
    async 'older backend failed replacement keeps accepted fan 2'() {
        let { applet, daemon } = await start({ old: true });
        daemon.hold('SET_FAN_SPEED 1');
        speed(applet, 5);
        await advance(300);
        daemon.fails['SET_FAN_MODE MAX'] = 'ERROR: Failed to write fan mode';
        applet._setFanMode('MAX');
        await settle();
        daemon.release();
        await advance(GAP + 5000);
        assert.deepStrictEqual([daemon.mode, daemon.fans], ['MANUAL', [4714, 4929]]);
    },
    async 'brightness before the Manual acknowledgement'() {
        let { applet, daemon } = await start({ mode: 'AUTO', fans: [4714, 4900] });
        daemon.hold('SET_FAN_MODE');
        applet._setFanMode('MANUAL');
        await settle();
        applet._setBrightness(10);
        daemon.release();
        await advance(GAP + 3000);
        assert.deepStrictEqual([daemon.mode, daemon.fans, daemon.brightness], ['MANUAL', [4714, 4929], 10]);
    },
    async 'brightness before the fan 1 acknowledgement'() {
        let { applet, daemon } = await start();
        daemon.hold('SET_FAN_SPEED');
        speed(applet, 5);
        await advance(300);
        applet._setBrightness(10);
        daemon.release();
        await advance(GAP + 3000);
        assert.deepStrictEqual([daemon.fans, daemon.brightness], [[4714, 4929], 10]);
    },
    async 'brightness and style during the gap'() {
        let { applet, daemon } = await start();
        speed(applet, 5);
        await advance(3000);
        applet._setBrightness(10);
        applet._setEffect('BREATHE');
        await advance(GAP + 3000);
        assert.deepStrictEqual([daemon.fans, daemon.effect], [[4714, 4929], 'BREATHE 50']);
    },
    async 'off after a brightness movement stays off'() {
        let { applet, daemon } = await start();
        move(applet._kbdSlider, 128 / 255);
        await advance(100);
        applet._kbdSwitch.emit('toggled', false);
        await advance(5000);
        assert.strictEqual(daemon.brightness, 0);
        assert.strictEqual(applet._kbdSlider.step, 0);
        assert.deepStrictEqual(daemon.sets(), ['SET_KBD_BRIGHTNESS 0']);
    },
    async 'a brightness movement after off counts'() {
        let { applet, daemon } = await start();
        applet._kbdSwitch.emit('toggled', false);
        move(applet._kbdSlider, 128 / 255);
        await advance(5000);
        assert.strictEqual(daemon.brightness, 128);
    },
    async 'removed before the slider has rested'() {
        let { applet, daemon } = await start();
        speed(applet, 5);
        applet.on_applet_removed_from_panel();
        await advance(GAP + 3000);
        assert.deepStrictEqual(daemon.fans, [4714, 4929]);
    },
    async 'removed before the Manual acknowledgement'() {
        let { applet, daemon } = await start({ mode: 'AUTO', fans: [4714, 4900] });
        daemon.hold('SET_FAN_MODE');
        applet._setFanMode('MANUAL');
        await settle();
        applet.on_applet_removed_from_panel();
        daemon.release();
        await advance(GAP + 3000);
        assert.deepStrictEqual([daemon.mode, daemon.fans], ['MANUAL', [4714, 4929]]);
    },
    async 'removed before the fan 1 acknowledgement'() {
        let { applet, daemon } = await start();
        daemon.hold('SET_FAN_SPEED');
        speed(applet, 5);
        await advance(300);
        applet.on_applet_removed_from_panel();
        daemon.release();
        await advance(GAP + 3000);
        assert.deepStrictEqual(daemon.fans, [4714, 4929]);
    },
    async 'removed during the gap'() {
        let { applet, daemon } = await start();
        speed(applet, 5);
        await advance(3000);
        applet.on_applet_removed_from_panel();
        await advance(GAP + 3000);
        assert.deepStrictEqual(daemon.fans, [4714, 4929]);
    },
    async 'another program switches Manual, Auto, Manual during the gap'() {
        let { applet, daemon } = await start();
        speed(applet, 5);
        await advance(3000);
        other(daemon, 'SET_FAN_MODE AUTO');
        other(daemon, 'SET_FAN_MODE MANUAL');
        await advance(GAP + 3000);
        assert.deepStrictEqual(daemon.fans, [4714, 2000]);
    },
    async 'another program sets other speeds during the gap'() {
        let { applet, daemon } = await start();
        speed(applet, 5);
        await advance(3000);
        other(daemon, 'SET_FAN_SPEEDS 3086 3171');
        await advance(2 * GAP);
        assert.deepStrictEqual(daemon.fans, [3086, 3171]);
        assert.strictEqual(applet._fanSlider.step, 2);
    },
    async 'another mode during the gap cancels fan 2'() {
        let { applet, daemon } = await start();
        speed(applet, 5);
        await advance(3000);
        applet._setFanMode('MAX');
        await advance(GAP + 3000);
        assert.deepStrictEqual([daemon.mode, daemon.fans], ['MAX', [4714, 2000]]);
    },
    async 'a mode that fails during the gap does not cancel fan 2'() {
        let { applet, daemon } = await start();
        speed(applet, 5);
        await advance(1000);
        daemon.fails['SET_FAN_MODE MAX'] = 'ERROR: Failed to write fan mode';
        applet._setFanMode('MAX');
        await settle();
        assert.match(applet._fanNote.text, /Could not switch to Max .*The fans are (still )?on Manual/);
        await advance(GAP + 3000);
        assert.deepStrictEqual([daemon.mode, daemon.fans, applet._fanModes.selected], ['MANUAL', [4714, 4929], 'MANUAL']);
    },
    async 'a speed that fails during the gap does not cancel fan 2'() {
        let { applet, daemon } = await start();
        speed(applet, 5);
        await advance(1000);
        daemon.fails.fan1 = true;
        speed(applet, 7);
        await advance(1000);
        assert.match(applet._fanNote.text, /Could not set .*Move the slider/);
        await advance(GAP + 3000);
        assert.deepStrictEqual(daemon.fans, [4714, 4929]);
    },
    async 'a failure of fan 2 is reported'() {
        let { applet, daemon } = await start();
        daemon.fails.fan2 = true;
        speed(applet, 5);
        await advance(GAP + 3000);
        assert.match(applet._fanNote.text, /Could not set fan 2 .*Move the slider/);
    },
    async 'Manual given up by the backend is reported'() {
        let { applet, daemon } = await start({ mode: 'AUTO' });
        daemon.fails.fan2 = true;
        applet._setFanMode('MANUAL');
        await advance(GAP + 3000);
        assert.strictEqual(applet._fanModes.selected, 'AUTO');
        assert.match(applet._fanNote.text, /Could not set fan 2 .*The fans are on Auto/);
    },
    async 'one failed colour reading does not hide the styles'() {
        for (let keyboard of ['SINGLE_ZONE', 'FOUR_ZONE']) {
            for (let effect of ['RAINBOW 50', 'STATIC 50']) {
                for (let failing of ['GET_KEYBOARD_COLOR', 'GET_KEYBOARD_TYPE']) {
                    let { applet, daemon } = await start({ keyboard, effect, fails: { [failing]: 'ERROR: RGB File not found' } });
                    delete daemon.fails[failing];
                    await advance(4100);
                    assert.strictEqual(applet._effects.row.actor.visible, true, keyboard + ' ' + effect);
                    assert.strictEqual(applet._keyboard, keyboard);
                }
            }
        }
    },
    async 'a light without colours has no styles'() {
        let { applet } = await start({ effect: 'STATIC 50', fails: { GET_KEYBOARD_COLOR: 'ERROR: RGB File not found' } });
        assert.strictEqual(applet._effects.row.actor.visible, false);
    },
    async 'an older backend gets both fans too'() {
        let { applet, daemon } = await start({ old: true, mode: 'AUTO', fans: [4714, 4900] });
        applet._setFanMode('MANUAL');
        await advance(GAP + 5000);
        assert.deepStrictEqual([daemon.mode, daemon.fans], ['MANUAL', [4714, 4929]]);
        assert.ok(!applet._fanNote.has_style_class_name('victus-error'), applet._fanNote.text);
        speed(applet, 2);
        await advance(1000);
        applet.on_applet_removed_from_panel();
        await advance(GAP + 3000);
        assert.deepStrictEqual(daemon.fans, [3086, 3171]);
    },
    async 'an older backend drops fan 2 after a mode cycle'() {
        let { applet, daemon } = await start({ old: true });
        speed(applet, 5);
        await advance(3000);
        other(daemon, 'SET_FAN_MODE AUTO');
        other(daemon, 'SET_FAN_MODE MANUAL');
        await advance(GAP + 3000);
        assert.deepStrictEqual(daemon.fans, [4714, 2000]);
    },
    async 'an older backend that restarts gets no fan 2 from before'() {
        let { applet, daemon } = await start({ old: true });
        daemon.mangle['SET_FAN_SPEED 1'] = () => ({ bytes: Buffer.alloc(0), close: true });
        speed(applet, 5);
        await advance(GAP + 5000);
        assert.ok(!daemon.sets().some(line => line.startsWith('SET_FAN_SPEED 2')));
        assert.strictEqual(applet._connected, true);
    },
    async 'broken replies to a fan command'() {
        let broken = {
            truncated: reply => ({ bytes: frame(reply).subarray(0, 5), close: true }),
            oversized: () => ({ bytes: Buffer.from([0, 0, 1, 0]) }),
            closed: () => ({ bytes: Buffer.alloc(0), close: true }),
        };
        for (let kind in broken) {
            let { applet, daemon } = await start();
            daemon.mangle['SET_FAN_SPEED'] = broken[kind];
            speed(applet, 5);
            await advance(300);
            assert.strictEqual(daemon.sets().length, 1, kind + ': a command must not be repeated');
            await advance(GAP + 3000);
            assert.strictEqual(applet._connected, true, kind + ': the applet should recover');
        }
    },
    async 'the service restarts during the gap'() {
        let { applet, daemon } = await start();
        speed(applet, 5);
        await advance(1000);
        daemon.running = false;
        daemon.generation++;
        await advance(3000);
        assert.strictEqual(applet._connected, false);
        daemon.running = true;
        daemon.log.length = 0;
        await advance(GAP + 5000);
        assert.strictEqual(applet._connected, true);
        assert.deepStrictEqual(daemon.sets(), []);
    },
};

(async () => {
    let failed = 0;
    for (let name in tests) {
        try {
            await tests[name]();
            console.log('ok    ' + name);
        } catch (error) {
            failed++;
            console.log('FAIL  ' + name + '\n      ' + String(error.message).replace(/\s+/g, ' ').slice(0, 300));
        }
    }
    console.log(failed + ' of ' + Object.keys(tests).length + ' failed');
    process.exit(failed ? 1 : 0);
})();
