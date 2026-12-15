/* Victus Control - Cinnamon applet
 *
 * Fan mode, fan speed and keyboard lighting from the panel, so the desktop app
 * is not needed for everyday adjustments. Talks to victus-backend over its unix
 * socket using the same length-prefixed protocol as the GTK app.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

const Applet = imports.ui.applet;
const Atk = imports.gi.Atk;
const Cairo = imports.cairo;
const Clutter = imports.gi.Clutter;
const Gio = imports.gi.Gio;
const GLib = imports.gi.GLib;
const Main = imports.ui.main;
const Pango = imports.gi.Pango;
const PopupMenu = imports.ui.popupMenu;
const Settings = imports.ui.settings;
const St = imports.gi.St;
const Tooltips = imports.ui.tooltips;
const Util = imports.misc.util;

const UUID = 'victus-control@hjlabs.in';
const SOCKET_PATH = '/run/victus-control/victus_backend.sock';
const GROUP = 'victus';

// The same eight steps as the desktop app.
const MIN_RPM = 2000;
const RPM_STEPS = 8;
const DEFAULT_FAN_MAX_RPM = [5800, 6100];
// What the backend waits between the fans: the firmware ignores a speed that
// comes sooner after the other fan's.
const FAN_GAP_SECONDS = 10;

const WARM = 70;
const HOT = 85;

const FAN_MODES = [
    { id: 'AUTO', label: 'Auto', does: 'The firmware runs the fans',
        tip: "The laptop's firmware runs the fans. Quietest, but slow to react to heat." },
    { id: 'BETTER_AUTO', label: 'Better Auto', does: 'Better Auto runs the fans',
        tip: 'Speeds up early as the laptop gets warm or busy. Best for most people.' },
    { id: 'MANUAL', label: 'Manual', does: 'Fans fixed by you',
        tip: 'The fans stay at the speed you set, even if the laptop gets hotter.' },
    { id: 'MAX', label: 'Max', does: 'Fans set to full speed', loud: true,
        tip: 'Both fans at full speed all the time. Coolest and loudest.' },
];

const EFFECTS = [
    { id: 'STATIC', label: 'Solid', tip: 'One steady colour. Choose it in the Victus Control window.' },
    { id: 'RAINBOW', label: 'Rainbow', tip: 'The whole keyboard moves through all colours.' },
    { id: 'BREATHE', label: 'Breathe', tip: 'Your last colour fades in and out.' },
    { id: 'FLOW', label: 'Flow', tip: 'The colours travel across the keyboard from left to right.' },
];

// Seconds one effect cycle takes at speed 1 and 100, as in backend/src/effects.cpp.
const SLOWEST_PERIOD = 24;
const FASTEST_PERIOD = 1.2;

// Menu-open refresh rate. Closed-menu rate comes from settings, because the
// panel only needs an occasional number and polling is not free.
const ACTIVE_POLL_SECONDS = 2;
// Longer than anything the backend does on purpose.
const REPLY_TIMEOUT_SECONDS = 30;
// A slider sends one command when it comes to rest, not one per pixel.
const SLIDER_REST_MS = 250;

const HISTORY_SECONDS = 600;

// Categorical slots validated for CVD separation, the same pair the desktop app
// uses. Deliberately not the amber/red used for temperature state.
const SERIES_A = [0x39 / 255, 0x87 / 255, 0xe5 / 255];   // blue
const SERIES_B = [0xd5 / 255, 0x51 / 255, 0x81 / 255];   // magenta

const DIM = 205;        // opacity of secondary text; keeps more than 4.5:1

function clamp(value, low, high) {
    return Math.max(low, Math.min(high, value));
}

function isError(reply) {
    return reply.indexOf('ERROR') === 0;
}

// What a backend says to a command from after its time.
function isUnknown(reply) {
    return reply === 'ERROR: Unknown command' || reply.indexOf('ERROR: Invalid fan mode') === 0;
}

// "ERROR: Failed to write" -> "Failed to write"
function detailOf(reply) {
    return reply.replace(/^ERROR:?\s*/, '') || 'no reason given';
}

function modeOf(id) {
    return FAN_MODES.find(mode => mode.id === id);
}

// ---- backend -----------------------------------------------------------------

function encode(command) {
    let text = new TextEncoder().encode(command);
    let bytes = new Uint8Array(4 + text.length);
    for (let i = 0; i < 4; i++)
        bytes[i] = (text.length >> (8 * i)) & 0xff;
    bytes.set(text, 4);
    return bytes;
}

/* One connection, one command at a time, never blocking the desktop. Changes go
 * ahead of waiting readings, so a click does not queue behind a slow refresh. */
class Backend {
    constructor() {
        this._jobs = [];
        this._busy = false;
        this._closing = false;
        this._connection = null;
        this.onReconnect = null;
    }

    send(command) {
        return new Promise((resolve, reject) => {
            if (this._closing) {
                reject(new Error('closed'));
                return;
            }
            this._add({ command, resolve, reject });
            this._pump();
        });
    }

    _add(job) {
        let firstReading = this._jobs.findIndex(other => other.command.indexOf('SET_') !== 0);
        if (job.command.indexOf('SET_') === 0 && firstReading >= 0)
            this._jobs.splice(firstReading, 0, job);
        else
            this._jobs.push(job);
    }

    // Finishes what is under way and delivers the changes still waiting. Closing
    // under a running request would make the backend write to a dead socket.
    close() {
        this._closing = true;
        this._jobs = this._jobs.filter(job => job.command.indexOf('SET_') === 0);
        this._pump();
    }

    async _pump() {
        if (this._busy)
            return;
        this._busy = true;
        while (this._jobs.length > 0) {
            let job = this._jobs.shift();
            try {
                job.resolve(await this._deliver(job.command));
            } catch (e) {
                this._disconnect();
                job.reject(e);
            }
        }
        this._busy = false;
        if (this._closing)
            this._disconnect();
    }

    _disconnect() {
        if (this._connection) {
            try {
                this._connection.close(null);
            } catch (e) {
                // Already gone; nothing useful to do.
            }
        }
        this._connection = null;
    }

    /* A backend from before the two-fan commands refuses them without doing
     * anything, and then gets the single steps instead. They follow each other
     * at once: that backend keeps the gap itself, and drops fan 2 when the mode
     * changes meanwhile. It answers nothing else for those ten seconds. After a
     * lost connection the rest is dropped: a restarted backend may be in another
     * mode by then. */
    async _deliver(command) {
        let reply = await this._exchange(command);
        let both = /^(?:SET_FAN_SPEEDS|(SET_FAN_MODE MANUAL)) (\d+) (\d+)$/.exec(command);
        if (!both || !isUnknown(reply))
            return reply;

        reply = both[1] ? await this._exchange(both[1]) : 'OK';
        if (!isError(reply))
            reply = await this._exchange('SET_FAN_SPEED 1 ' + both[2], true);
        if (isError(reply))
            return reply;
        // Not worth the wait when something newer is in line already.
        if (this._jobs.some(job => job.command.indexOf('SET_FAN_') === 0))
            return 'ERROR: Replaced by a newer choice';
        return this._exchange('SET_FAN_SPEED 2 ' + both[3], true);
    }

    async _exchange(command, sameConnection) {
        let bytes = encode(command);
        let fresh = !this._connection;
        if (fresh && sameConnection)
            throw new Error('Connection lost');
        if (fresh)
            await this._connect();
        try {
            await this._write(bytes);
        } catch (e) {
            // The backend was restarted: nothing was delivered, so once more.
            if (fresh || sameConnection)
                throw e;
            this._disconnect();
            await this._connect();
            await this._write(bytes);
        }

        let head = await this._read(4);
        let length = (head[0] | (head[1] << 8) | (head[2] << 16) | (head[3] << 24)) >>> 0;
        if (length > 4096)
            throw new Error('Response too long: ' + length);
        return new TextDecoder().decode(await this._read(length)).trim();
    }

    _connect() {
        return new Promise((resolve, reject) => {
            let client = new Gio.SocketClient({ timeout: REPLY_TIMEOUT_SECONDS });
            client.connect_async(new Gio.UnixSocketAddress({ path: SOCKET_PATH }), null, (source, result) => {
                try {
                    this._connection = source.connect_finish(result);
                    resolve();
                } catch (e) {
                    reject(e);
                    return;
                }
                // A restarted backend may accept other things than before.
                if (this.onReconnect)
                    this.onReconnect();
            });
        });
    }

    async _write(bytes) {
        let stream = this._connection.get_output_stream();
        for (let offset = 0; offset < bytes.length;) {
            let part = GLib.Bytes.new(bytes.subarray(offset));
            offset += await new Promise((resolve, reject) => {
                stream.write_bytes_async(part, GLib.PRIORITY_DEFAULT, null, (source, result) => {
                    try {
                        resolve(source.write_bytes_finish(result));
                    } catch (e) {
                        reject(e);
                    }
                });
            });
        }
    }

    async _read(length) {
        let stream = this._connection.get_input_stream();
        let out = new Uint8Array(length);
        for (let offset = 0; offset < length;) {
            let chunk = await new Promise((resolve, reject) => {
                stream.read_bytes_async(length - offset, GLib.PRIORITY_DEFAULT, null, (source, result) => {
                    try {
                        resolve(source.read_bytes_finish(result).get_data() || new Uint8Array());
                    } catch (e) {
                        reject(e);
                    }
                });
            });
            if (chunk.length === 0)
                throw new Error('Socket closed while reading');
            out.set(chunk, offset);
            offset += chunk.length;
        }
        return out;
    }
}

// What is in the way, and the next step. The same words as in the desktop app.
function explain(error) {
    if (error.matches && error.matches(Gio.IOErrorEnum, Gio.IOErrorEnum.PERMISSION_DENIED)) {
        let user = GLib.get_user_name();
        let [inGroup, hasGroup] = groupState(user);
        if (hasGroup)
            return { title: 'Connection refused',
                text: 'You are in the victus group, so the access rights of the service are wrong. Restarting it sets them anew. Run in a terminal:',
                command: 'sudo systemctl restart victus-backend' };
        if (inGroup)
            return { title: 'Log out and back in',
                text: 'You were added to the victus group, but this session started before that.' };
        return { title: 'You do not have access yet',
            text: 'Only members of the victus group may control the fans. Run this in a terminal, then log out and back in:',
            command: 'sudo usermod -aG ' + GROUP + ' ' + user };
    }
    if (error.matches && error.matches(Gio.IOErrorEnum, Gio.IOErrorEnum.TIMED_OUT))
        return { title: 'The service does not answer',
            text: 'It is running but has stopped reacting. Restart it in a terminal:',
            command: 'sudo systemctl restart victus-backend' };
    return { title: 'The service is not running',
        text: 'Victus Control needs the background service victus-backend. Start it in a terminal:',
        command: 'sudo systemctl start victus-backend' };
}

// [listed in the group, this session already has its rights]
function groupState(user) {
    try {
        let read = path => new TextDecoder().decode(GLib.file_get_contents(path)[1]);
        let entry = read('/etc/group').split('\n').map(line => line.split(':')).find(parts => parts[0] === GROUP);
        if (!entry)
            return [false, false];
        let mine = /^Groups:\s*(.*)$/m.exec(read('/proc/self/status'))[1].split(/\s+/);
        return [entry[3].split(',').indexOf(user) >= 0, mine.indexOf(entry[2]) >= 0];
    } catch (e) {
        return [false, false];
    }
}

// ---- building blocks ---------------------------------------------------------

function put(box, child, expand) {
    box.add(child, { expand: !!expand, x_fill: true, y_fill: false, y_align: St.Align.MIDDLE });
    return child;
}

function makeLabel(text, styleClass) {
    let label = new St.Label({ text: text || '', style_class: styleClass || '' });
    label.clutter_text.ellipsize = Pango.EllipsizeMode.END;
    return label;
}

// Text that breaks into lines; its class gives it a width.
function makeText(styleClass) {
    let label = makeLabel('', styleClass);
    label.clutter_text.line_wrap = true;
    label.clutter_text.line_wrap_mode = Pango.WrapMode.WORD_CHAR;
    label.clutter_text.ellipsize = Pango.EllipsizeMode.NONE;
    return label;
}

function setText(label, text) {
    if (label.text !== text)
        label.text = text;
    label.visible = text !== '';
}

function makeIcon(name, size) {
    return new St.Icon({ icon_name: name, icon_type: St.IconType.SYMBOLIC, icon_size: size });
}

function setLevel(actor, level) {
    ['warn', 'hot'].forEach(name => {
        if (name === level)
            actor.add_style_class_name('victus-' + name);
        else
            actor.remove_style_class_name('victus-' + name);
    });
}

// A menu row that only holds other things. The theme greys out rows that cannot
// be activated, which is wrong for readings and for live buttons.
function makeRow(child) {
    let item = new PopupMenu.PopupBaseMenuItem({ reactive: false });
    item.actor.remove_style_pseudo_class('insensitive');
    item.actor.add_style_class_name('victus-item');
    item.addActor(child, { span: -1, expand: true });
    return item;
}

function makeButton({ text, icon, tip, quiet, onClick }) {
    let box = new St.BoxLayout({ style_class: 'victus-button-box' });
    let button = new St.Button({ style_class: 'victus-button', can_focus: true, reactive: true, track_hover: true, child: box });
    if (quiet)
        button.add_style_class_name('victus-quiet');
    if (icon)
        put(box, makeIcon(icon, 16));
    if (text) {
        button.textLabel = makeLabel(text);
        put(box, button.textLabel);
    }
    if (tip)
        button.tooltip = new Tooltips.Tooltip(button, tip);
    button.accessible_name = text || tip;
    button.connect('clicked', onClick);
    return button;
}

/* Pick one of a few: every choice on show and one click away. */
class Segments {
    constructor(options, onPick) {
        this.actor = new St.Widget({ style_class: 'victus-segments victus-column',
            layout_manager: new Clutter.BoxLayout({ homogeneous: true, spacing: 3 }) });
        this._buttons = {};
        options.forEach(option => {
            let button = new St.Button({ style_class: 'victus-segment', child: makeLabel(option.label),
                can_focus: true, reactive: true, track_hover: true, x_expand: true });
            if (option.loud)
                button.add_style_class_name('victus-loud');
            button.accessible_role = Atk.Role.RADIO_BUTTON;
            button.accessible_name = option.label;
            button.tooltip = new Tooltips.Tooltip(button, option.tip);
            button.connect('clicked', () => {
                if (this.selected !== option.id)
                    onPick(option.id);
            });
            this._buttons[option.id] = button;
            this.actor.add_child(button);
        });
        this.row = makeRow(this.actor);
    }

    select(id) {
        if (this.selected === id)
            return;
        this.selected = id;
        for (let key in this._buttons) {
            let on = key === id, button = this._buttons[key];
            if (on) {
                button.add_style_pseudo_class('selected');
                button.add_accessible_state(Atk.StateType.CHECKED);
            } else {
                button.remove_style_pseudo_class('selected');
                button.remove_accessible_state(Atk.StateType.CHECKED);
            }
        }
    }

    offer(id, visible) {
        this._buttons[id].visible = visible;
    }
}

/* Icon, slider and the value in words. `steps` is the number of positions;
 * onRest runs once, when the slider has not moved for a moment. */
class ValueSlider {
    constructor({ icon, name, steps, format, onRest }) {
        this._steps = steps;
        this._format = format;
        this._onRest = onRest;
        this._timer = 0;
        this.step = 0;

        this.row = new PopupMenu.PopupSliderMenuItem(0);
        this.row.actor.add_style_class_name('victus-item');
        this.row.actor.accessible_name = name;
        let slider = this.row._slider;
        this.row.removeActor(slider);
        let box = new St.BoxLayout({ style_class: 'victus-slider victus-column' });
        this.tooltip = new Tooltips.Tooltip(box, name);
        put(box, makeIcon(icon, 16));
        put(box, slider, true);
        this._value = makeLabel('', 'victus-slider-value');
        put(box, this._value);
        this.row.addActor(box, { span: -1, expand: true });

        this.row.connect('value-changed', (item, value) => {
            let step = Math.round(value * (steps - 1));
            // Keys and the wheel move by less than one step of a coarse slider.
            if (!item._dragging && step === this.step)
                step = clamp(step + Math.sign(value - this.step / (steps - 1)), 0, steps - 1);
            this._show(step);
            if (this._timer)
                GLib.source_remove(this._timer);
            this._timer = GLib.timeout_add(GLib.PRIORITY_DEFAULT, SLIDER_REST_MS, () => {
                this._timer = 0;
                this._onRest(this.step);
                return GLib.SOURCE_REMOVE;
            });
        });
    }

    // The user is moving it, or has just done so.
    get moving() {
        return this._timer !== 0 || this.row._dragging;
    }

    _show(step) {
        this.step = step;
        this.row.setValue(step / (this._steps - 1));
        this._value.text = this._format(step);
    }

    // From the backend; sends nothing back.
    set(step) {
        if (!this.moving)
            this._show(clamp(Math.round(step), 0, this._steps - 1));
    }

    cancel() {
        if (this._timer)
            GLib.source_remove(this._timer);
        this._timer = 0;
    }

    // Sends now what would be sent when the slider rests.
    flush() {
        if (!this._timer)
            return;
        this.cancel();
        this._onRest(this.step);
    }
}

/* The last ten minutes of one measure. Temperature and RPM never share a plot:
 * two unrelated scales on one grid would imply a relationship that is not there. */
class History {
    constructor(title, colour, minSpan, roundTo) {
        this._title = title;
        this._colour = colour;
        this._minSpan = minSpan;
        this._roundTo = roundTo;
        this._points = [];
        this.area = new St.DrawingArea({ style_class: 'victus-graph' });
        this.area.connect('repaint', () => this._repaint());
        this.row = makeRow(this.area);
    }

    push(value) {
        let now = GLib.get_monotonic_time() / 1e6;
        this._points.push([now, value]);
        while (this._points[0][0] < now - HISTORY_SECONDS)
            this._points.shift();
        this.area.queue_repaint();
    }

    _repaint() {
        let cr = this.area.get_context();
        let [width, height] = this.area.get_surface_size();
        let ink = this.area.get_theme_node().get_foreground_color();
        let scale = global.ui_scale || 1;
        let inkAt = alpha => cr.setSourceRGBA(ink.red / 255, ink.green / 255, ink.blue / 255, alpha);
        let text = (string, x, y, align) => {
            let extents = cr.textExtents(string);
            cr.moveTo(x - extents.xAdvance * align, y);
            cr.showText(string);
        };

        let left = 36 * scale, right = width - 44 * scale, top = 24 * scale, bottom = height - 17 * scale;
        cr.selectFontFace('sans', Cairo.FontSlant.NORMAL, Cairo.FontWeight.NORMAL);
        cr.setFontSize(11 * scale);
        inkAt(0.85);
        text(this._title, 0, 12 * scale, 0);

        if (this._points.length < 2) {
            text('Collecting readings…', (left + right) / 2, (top + bottom) / 2, 0.5);
            cr.$dispose();
            return;
        }

        // Fitted to the data: a fan near its ceiling would be a flat line on an
        // axis from zero, hiding the variation worth seeing.
        let values = this._points.map(point => point[1]);
        let low = Math.min.apply(null, values), high = Math.max.apply(null, values);
        let spare = Math.max(0, this._minSpan - (high - low)) / 2;
        low = Math.max(0, Math.floor((low - spare) / this._roundTo) * this._roundTo);
        high = Math.ceil((high + spare) / this._roundTo) * this._roundTo;

        let now = GLib.get_monotonic_time() / 1e6;
        let toX = time => right - (now - time) / HISTORY_SECONDS * (right - left);
        let toY = value => bottom - (value - low) / (high - low) * (bottom - top);

        cr.setLineWidth(scale);
        [low, high].forEach(value => {
            inkAt(0.2);
            cr.moveTo(left, Math.round(toY(value)) + 0.5);
            cr.lineTo(right, Math.round(toY(value)) + 0.5);
            cr.stroke();
            inkAt(0.75);
            text(String(value), left - 6 * scale, toY(value) + 4 * scale, 1);
        });
        text('10 min ago', left, height - 2 * scale, 0);
        text('now', right, height - 2 * scale, 1);

        cr.setLineWidth(2 * scale);
        cr.setLineJoin(Cairo.LineJoin.ROUND);
        cr.setSourceRGBA(this._colour[0], this._colour[1], this._colour[2], 1);
        this._points.forEach((point, i) => {
            if (i === 0)
                cr.moveTo(toX(point[0]), toY(point[1]));
            else
                cr.lineTo(toX(point[0]), toY(point[1]));
        });
        cr.stroke();

        let last = this._points[this._points.length - 1];
        cr.arc(toX(last[0]), toY(last[1]), 3 * scale, 0, 2 * Math.PI);
        cr.fill();
        inkAt(1);
        text(String(Math.round(last[1])), toX(last[0]) + 7 * scale, toY(last[1]) + 4 * scale, 0);
        cr.$dispose();
    }
}

// ---- applet ------------------------------------------------------------------

class VictusApplet extends Applet.TextIconApplet {
    _init(metadata, orientation, panelHeight, instanceId) {
        super._init(orientation, panelHeight, instanceId);

        this.setAllowedLayout(Applet.AllowedLayout.BOTH);
        this.set_applet_icon_symbolic_name('weather-windy');
        this.set_applet_label('');
        this.set_applet_tooltip('Victus Control');

        this._destroyed = false;
        this._pollSource = 0;
        this._copiedTimer = 0;
        this._refreshing = false;
        this._needsProbe = true;
        // Count what the user changed, so that older answers are ignored. One
        // for each half of the menu: neither interrupts the other.
        this._fanChanges = 0;
        this._kbdChanges = 0;
        // The backend sets fan 2 some time after fan 1, with or without this
        // applet. True until it has said how that went.
        this._fan2Pending = false;

        this._fanMode = '';
        this._effect = '';
        // SUPPORTED | UNSUPPORTED | DISABLED, from GET_FAN_TARGET_SUPPORT.
        this._fanSupport = 'SUPPORTED';
        this._keyboard = 'SINGLE_ZONE';
        this._hasColours = true;
        this._fanMaxRpm = DEFAULT_FAN_MAX_RPM.slice();
        this._level = '';

        this._backend = new Backend();
        this._backend.onReconnect = () => { this._needsProbe = true; };

        this.settings = new Settings.AppletSettings(this, UUID, instanceId);
        this.settings.bind('panel-display', 'panelDisplay', () => this._refresh());
        this.settings.bind('idle-poll-seconds', 'idlePollSeconds', () => this._reschedule());
        this.settings.bind('show-graphs', 'showGraphs', () => this._showParts());

        this.menuManager = new PopupMenu.PopupMenuManager(this);
        this.menu = new Applet.AppletPopupMenu(this, orientation);
        this.menuManager.addMenu(this.menu);
        this._buildMenu();

        this.menu.connect('open-state-changed', (menu, isOpen) => {
            this._menuOpen = isOpen;
            this._reschedule();
            if (isOpen) {
                this._refresh();
            } else {
                // An old error is not news next time.
                if (!this._fan2Pending)
                    this._setFanNote('');
                this._setKbdNote('');
            }
        });

        this._refresh();
        this._reschedule();
    }

    // ---- menu ---------------------------------------------------------------

    _buildMenu() {
        this.menu.box.add_style_class_name('victus-menu');

        // The answer: is it cool enough, and who runs the fans.
        let hero = new St.BoxLayout({ style_class: 'victus-hero' });
        this._heroIcon = makeIcon('content-loading-symbolic', 22);
        this._badge = new St.Bin({ style_class: 'victus-badge', child: this._heroIcon });
        let words = new St.BoxLayout({ vertical: true });
        this._title = makeLabel('Connecting…', 'victus-title');
        this._detail = makeText('victus-hero-text');
        this._detail.opacity = DIM;
        words.add(this._title);
        words.add(this._detail);
        put(hero, this._badge);
        put(hero, words, true);
        this.menu.addMenuItem(makeRow(hero));
        setText(this._detail, '');

        this._helpButton = makeButton({ text: 'Switch', onClick: () => this._setFanMode(this._helpMode) });
        this._helpButton.add_style_class_name('victus-primary');
        this._helpRow = makeRow(this._helpButton);
        this.menu.addMenuItem(this._helpRow);

        // Instead of everything below while the backend cannot be reached.
        this._command = makeText('victus-command');
        this._copyButton = makeButton({ text: 'Copy the command', icon: 'edit-copy-symbolic', onClick: () => this._copyCommand() });
        this._commandRow = makeRow(this._command);
        this._copyRow = makeRow(this._copyButton);
        this.menu.addMenuItem(this._commandRow);
        this.menu.addMenuItem(this._copyRow);

        // Readings
        let tiles = new St.Widget({ style_class: 'victus-column',
            layout_manager: new Clutter.BoxLayout({ homogeneous: true, spacing: 6 }) });
        this._tiles = {};
        [['cpu', 'CPU'], ['gpu', 'GPU'], ['fan1', 'Fan 1'], ['fan2', 'Fan 2']].forEach(([key, name]) => {
            let tile = new St.BoxLayout({ vertical: true, style_class: 'victus-tile', x_expand: true });
            let parts = { tile, value: makeLabel('–', 'victus-value'), note: makeLabel('', 'victus-small') };
            let caption = makeLabel(name, 'victus-small');
            caption.opacity = parts.note.opacity = DIM;
            [caption, parts.value, parts.note].forEach(label => {
                tile.add(label, { x_fill: false, x_align: St.Align.MIDDLE });
            });
            this._tiles[key] = parts;
            tiles.add_child(tile);
        });
        this._tilesRow = makeRow(tiles);
        this.menu.addMenuItem(this._tilesRow);

        // Fans
        this._fanCaption = makeRow(makeLabel('Fan mode', 'victus-section'));
        this._fanCaption.actor.add_style_class_name('victus-group');
        this.menu.addMenuItem(this._fanCaption);
        this._fanModes = new Segments(FAN_MODES, mode => this._setFanMode(mode));
        this.menu.addMenuItem(this._fanModes.row);
        this._fanSlider = new ValueSlider({ icon: 'weather-windy-symbolic', name: 'Speed of both fans', steps: RPM_STEPS,
            format: step => this._rpm(0, step) + ' RPM', onRest: step => this._setFanSpeed(step) });
        this.menu.addMenuItem(this._fanSlider.row);
        this._fanNote = makeText('victus-wrap');
        this._fanNoteRow = makeRow(this._fanNote);
        this.menu.addMenuItem(this._fanNoteRow);

        // Keyboard
        this._kbdSwitch = new PopupMenu.PopupSwitchMenuItem('Keyboard light', false);
        this._kbdSwitch.actor.add_style_class_name('victus-item');
        this._kbdSwitch.actor.add_style_class_name('victus-group');
        this._kbdSwitch.label.add_style_class_name('victus-section');
        this._kbdSwitch.connect('toggled', (item, on) => this._setPower(on));
        this.menu.addMenuItem(this._kbdSwitch);
        this._kbdSlider = new ValueSlider({ icon: 'keyboard-brightness-symbolic', name: 'Brightness', steps: 256,
            format: step => Math.round(step / 2.55) + ' %', onRest: step => this._setBrightness(step) });
        this.menu.addMenuItem(this._kbdSlider.row);
        this._effects = new Segments(EFFECTS, effect => this._setEffect(effect));
        this.menu.addMenuItem(this._effects.row);
        this._speedSlider = new ValueSlider({ icon: 'media-playlist-repeat-symbolic', name: 'Speed of the effect', steps: 100,
            format: step => 'every ' + Math.round(SLOWEST_PERIOD + step / 99 * (FASTEST_PERIOD - SLOWEST_PERIOD)) + ' s',
            onRest: step => this._setEffectSpeed(step + 1) });
        this._speedSlider.set(49);
        this.menu.addMenuItem(this._speedSlider.row);
        this._kbdNote = makeText('victus-wrap');
        this._kbdNoteRow = makeRow(this._kbdNote);
        this.menu.addMenuItem(this._kbdNoteRow);

        // History
        this._tempHistory = new History('CPU temperature, °C', SERIES_A, 10, 5);
        this._fanHistory = new History('Fan 1 speed, RPM', SERIES_B, 400, 100);
        this.menu.addMenuItem(this._tempHistory.row);
        this.menu.addMenuItem(this._fanHistory.row);

        // Footer
        let footer = new St.BoxLayout({ style_class: 'victus-column' });
        put(footer, makeButton({ text: 'Open Victus Control', icon: 'preferences-system-symbolic', quiet: true,
            tip: 'Keyboard colours and longer charts', onClick: () => {
                this.menu.close();
                Util.spawnCommandLine('victus-control');
            } }));
        footer.add(new St.Widget(), { expand: true });
        this._graphButton = makeButton({ text: 'History', icon: 'document-open-recent-symbolic', quiet: true,
            tip: 'Show or hide the last ten minutes',
            onClick: () => {
                this.showGraphs = !this.showGraphs;
                this.settings.setValue('show-graphs', this.showGraphs);
                this._showParts();
            } });
        put(footer, this._graphButton);
        this._footer = makeRow(footer);
        this._footer.actor.add_style_class_name('victus-group');
        this.menu.addMenuItem(this._footer);

        this._setFanNote('');
        this._setKbdNote('');
        this._showParts();
    }

    // Only what this laptop has and what does something right now.
    _showParts() {
        let up = this._connected === true;
        let modes = up && this._fanSupport !== 'DISABLED';
        let keyboard = up && this._keyboard !== 'NONE';
        let graphs = up && this.showGraphs !== false;
        let show = (row, visible) => { row.actor.visible = visible; };

        show(this._commandRow, this._connected === false && this._command.text !== '');
        show(this._copyRow, this._connected === false && this._command.text !== '');
        show(this._tilesRow, up);
        show(this._helpRow, up && !!this._helpMode);

        show(this._fanCaption, up);
        show(this._fanModes.row, modes);
        // MANUAL and Better Auto both steer through fan*_target, which an
        // UNSUPPORTED board does not expose.
        this._fanModes.offer('MANUAL', this._fanSupport === 'SUPPORTED');
        this._fanModes.offer('BETTER_AUTO', this._fanSupport === 'SUPPORTED');
        show(this._fanSlider.row, modes && this._fanSupport === 'SUPPORTED' && this._fanMode === 'MANUAL');
        show(this._fanNoteRow, up && this._fanNote.text !== '');

        show(this._kbdSwitch, keyboard);
        // Four-zone keyboards only know on and off.
        show(this._kbdSlider.row, keyboard && this._keyboard !== 'FOUR_ZONE');
        show(this._effects.row, keyboard && this._hasColours);
        this._effects.offer('FLOW', this._keyboard === 'FOUR_ZONE');
        show(this._speedSlider.row, keyboard && this._hasColours && this._effect !== '' && this._effect !== 'STATIC');
        show(this._kbdNoteRow, keyboard && this._kbdNote.text !== '');

        show(this._tempHistory.row, graphs);
        show(this._fanHistory.row, graphs);
        this._graphButton.visible = up;
        this._graphButton.checked = graphs;
    }

    // Under the fan modes: what the mode does, or what went wrong.
    _setFanNote(error, progress) {
        let mode = modeOf(this._fanMode);
        let text = error || progress || (mode ? mode.tip : '');
        if (!error && !progress && this._fanSupport === 'DISABLED')
            text = 'Fan control is switched off on this laptop (VICTUS_NO_FAN_CONTROL=1), so the firmware runs the fans.';
        else if (!error && !progress && this._fanSupport === 'UNSUPPORTED')
            text += " This laptop's firmware does not accept fan speeds, so Better Auto and Manual are missing.";
        this._setNote(this._fanNote, this._fanNoteRow, text.trim(), !!error);
    }

    _setKbdNote(error) {
        this._setNote(this._kbdNote, this._kbdNoteRow, error, !!error);
    }

    _setNote(label, row, text, isProblem) {
        label.style_class = isProblem ? 'victus-error' : 'victus-wrap';
        label.opacity = isProblem ? 255 : DIM;
        label.text = text;
        row.actor.visible = this._connected === true && text !== '';
    }

    _copyCommand() {
        St.Clipboard.get_default().set_text(St.ClipboardType.CLIPBOARD, this._command.text);
        this._copyButton.textLabel.text = 'Copied';
        if (this._copiedTimer)
            GLib.source_remove(this._copiedTimer);
        this._copiedTimer = GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, 2, () => {
            this._copiedTimer = 0;
            this._copyButton.textLabel.text = 'Copy the command';
            return GLib.SOURCE_REMOVE;
        });
    }

    on_applet_clicked() {
        this.menu.toggle();
    }

    // ---- actions ------------------------------------------------------------

    // Sends one change. Resolves to true, or to false after saying what failed.
    async _change(command, what, report) {
        let reply;
        try {
            reply = await this._backend.send(command);
        } catch (e) {
            if (!this._destroyed)
                this._showProblem(e);
            return false;
        }
        if (!isError(reply))
            return true;
        global.logError(UUID + ': ' + command + ': ' + reply);
        if (!this._destroyed) {
            let text = what + ' (' + detailOf(reply) + ').';
            report(text);
            if (!this._menuOpen)
                Main.notify('Victus Control', text);
        }
        return false;
    }

    async _setFanMode(mode) {
        let change = ++this._fanChanges;
        let before = this._fanMode;
        this._fan2Pending = false;
        this._fanSlider.cancel();

        // Shown at once and put back if it fails.
        this._fanMode = mode;
        this._fanModes.select(mode);
        this._setFanNote('', 'Switching to ' + modeOf(mode).label + '…');
        this._showParts();

        let command = 'SET_FAN_MODE ' + mode;
        // Manual has no speed of its own: carry on from the current one. The
        // speeds go along with the mode, so there is no Manual without them.
        if (mode === 'MANUAL') {
            this._fanSlider.set(this._stepFor(this._fan1 || MIN_RPM));
            command += ' ' + this._speeds(this._fanSlider.step);
        }

        let problem = '';
        let done = await this._change(command, 'Could not switch to ' + modeOf(mode).label, text => { problem = text; });
        if (this._destroyed || change !== this._fanChanges)
            return;
        if (done && mode === 'MANUAL') {
            this._fan1Accepted();
        } else if (done) {
            this._setFanNote('');
        } else if (problem) {
            // Say which mode is active now; that need not be the one before.
            let now = await this._backend.send('GET_FAN_MODE').catch(() => '');
            if (this._destroyed || change !== this._fanChanges)
                return;
            this._fanMode = modeOf(now) ? now : before;
            this._fanModes.select(this._fanMode);
            this._setFanNote(problem + this._modeNow());
            // Speeds accepted before this are still being set.
            this._fan2Pending = this._fanMode === 'MANUAL';
        }
        this._showSummary();
        this._showParts();
    }

    _modeNow() {
        let mode = modeOf(this._fanMode);
        return mode ? ' The fans are on ' + mode.label + '.' : '';
    }

    _rpm(fan, step) {
        return Math.round(MIN_RPM + (this._fanMaxRpm[fan] - MIN_RPM) * step / (RPM_STEPS - 1));
    }

    _stepFor(rpm) {
        return Math.round((rpm - MIN_RPM) / (this._fanMaxRpm[0] - MIN_RPM) * (RPM_STEPS - 1));
    }

    // Both fans at a step, the way the backend takes them.
    _speeds(step) {
        return this._rpm(0, step) + ' ' + this._rpm(1, step);
    }

    // Hands both speeds to the backend in one command. It sets fan 1 at once and
    // fan 2 after the gap, unless something newer comes first.
    async _setFanSpeed(step) {
        let change = ++this._fanChanges;
        this._fan2Pending = false;
        this._setFanNote('', 'Setting the fans…');
        let done = await this._change('SET_FAN_SPEEDS ' + this._speeds(step), 'Could not set the fans',
            text => {
                if (change === this._fanChanges)
                    this._setFanNote(text + ' Move the slider to try again.');
            });
        if (done && !this._destroyed && change === this._fanChanges)
            this._fan1Accepted();
    }

    _fan1Accepted() {
        this._fan2Pending = true;
        this._setFanNote('', 'Fan 1 is set. Fan 2 follows in ' + FAN_GAP_SECONDS + ' seconds.');
    }

    _showFan2Result(result) {
        this._fan2Pending = false;
        // An older backend does not know the question; it answered when all was done.
        if (isError(result) && !isUnknown(result)) {
            let text = 'Could not set fan 2 (' + detailOf(result) + ').';
            global.logError(UUID + ': ' + text);
            this._setFanNote(text + (this._fanMode === 'MANUAL' ? ' Move the slider to try again.' : this._modeNow()));
            if (!this._menuOpen)
                Main.notify('Victus Control', text);
        } else if (!this._fanNote.has_style_class_name('victus-error')) {
            this._setFanNote('');
        }
    }

    // Comes after whatever the brightness slider was still about to send.
    _setPower(on) {
        this._kbdSlider.cancel();
        this._setBrightness(on ? 255 : 0);
    }

    _setBrightness(value) {
        this._kbdChanges++;
        this._kbdSwitch.setToggleState(value > 0);
        this._kbdSlider.set(value);
        this._keyboardChange('SET_KBD_BRIGHTNESS ' + value, 'Could not change the light');
    }

    _setEffect(effect) {
        this._kbdChanges++;
        this._effect = effect;
        this._effects.select(effect);
        this._showParts();
        this._keyboardChange('SET_KBD_EFFECT ' + effect + ' ' + (this._speedSlider.step + 1), 'Could not change the style');
    }

    _setEffectSpeed(speed) {
        this._kbdChanges++;
        this._keyboardChange('SET_KBD_EFFECT ' + this._effect + ' ' + speed, 'Could not change the speed');
    }

    async _keyboardChange(command, what) {
        this._setKbdNote('');
        // After a failure the next reading puts the controls back.
        if (!await this._change(command, what, text => this._setKbdNote(text)) && !this._destroyed)
            this._refresh();
    }

    // ---- refresh ------------------------------------------------------------

    // Asks the backend what this board can do, so that the menu never offers
    // something that comes back as an error.
    async _probe() {
        this._needsProbe = false;
        let support = await this._backend.send('GET_FAN_TARGET_SUPPORT');
        // Older backends do not know this command; assume supported and let the
        // set call report the failure instead.
        this._fanSupport = ['UNSUPPORTED', 'DISABLED'].indexOf(support) >= 0 ? support : 'SUPPORTED';

        let keyboard = await this._backend.send('GET_KEYBOARD_TYPE');
        // A failed answer says nothing about the keyboard: keep what is known,
        // and ask again with the next reading.
        if (!isError(keyboard))
            this._keyboard = keyboard;
        if (this._keyboard !== 'NONE') {
            let colour = await this._backend.send('GET_KEYBOARD_COLOR');
            if (!isError(colour))
                this._coloursSeen = true;
            this._hasColours = this._coloursSeen === true;
            this._needsProbe = isError(keyboard) || !this._hasColours;
        }

        for (let fan = 0; fan < 2; fan++) {
            let max = parseInt(await this._backend.send('GET_FAN_MAX_SPEED ' + (fan + 1)), 10);
            this._fanMaxRpm[fan] = max > MIN_RPM ? max : DEFAULT_FAN_MAX_RPM[fan];
        }
    }

    async _refresh() {
        // A slow backend must not pile up questions.
        if (this._refreshing || this._destroyed)
            return;
        this._refreshing = true;
        try {
            await this._read();
        } catch (e) {
            if (!this._destroyed)
                this._showProblem(e);
        }
        this._refreshing = false;
    }

    async _read() {
        let fanChanges = this._fanChanges, kbdChanges = this._kbdChanges;
        let ask = command => this._backend.send(command);
        let number = async command => parseInt(await ask(command), 10);

        // Before the mode: if fan 2 fails, the backend may leave Manual.
        let result = this._fan2Pending ? await ask('GET_FAN_SPEEDS_RESULT') : 'PENDING';
        let mode = await ask('GET_FAN_MODE');
        if (this._needsProbe)
            await this._probe();
        let fan1 = await number('GET_FAN_SPEED 1');
        let cpu = await number('GET_CPU_TEMP');
        if (this._destroyed)
            return;

        // CPU temperature and fan 1 are read even while the menu is shut, so
        // their history has no gaps.
        if (!isNaN(cpu))
            this._tempHistory.push(cpu);
        if (!isNaN(fan1))
            this._fanHistory.push(fan1);
        this._fan1 = fan1;
        this._cpu = cpu;
        if (fanChanges === this._fanChanges) {
            this._fanMode = isError(mode) ? '' : mode;
            if (this._fan2Pending && result !== 'PENDING')
                this._showFan2Result(result);
        }
        this._showPanel();

        if (!this._menuOpen)
            return;

        let gpu = await ask('GET_GPU_TEMP');
        let fan2 = await number('GET_FAN_SPEED 2');
        let target = this._fanMode === 'MANUAL' ? await number('GET_MANUAL_FAN_TARGET') : NaN;
        let brightness = await number('GET_KBD_BRIGHTNESS');
        let [effect, speed] = (await ask('GET_KBD_EFFECT')).split(' ');
        if (this._destroyed)
            return;

        this._gpu = parseInt(gpu, 10);
        this._gpuAsleep = gpu === 'IDLE';
        this._fan2 = fan2;
        this._connected = true;

        // What the user changed in the meantime is newer than these answers.
        if (fanChanges === this._fanChanges) {
            this._fanModes.select(this._fanMode);
            if (!this._fan2Pending && !this._fanNote.has_style_class_name('victus-error'))
                this._setFanNote('');
            if (!isNaN(target))
                this._fanSlider.set(this._stepFor(target));
        }
        if (kbdChanges === this._kbdChanges) {
            if (!isNaN(brightness) && !this._kbdSlider.moving) {
                this._kbdSlider.set(brightness);
                this._kbdSwitch.setToggleState(brightness > 0);
            }
            let silent = isNaN(brightness) && effect === 'ERROR:';
            if (silent)
                this._setKbdNote('The keyboard light does not answer.');
            else if (this._kbdSilent)
                this._setKbdNote('');
            this._kbdSilent = silent;
            if (effect !== 'ERROR:') {
                this._effect = effect;
                this._effects.select(effect);
                // Only a light with colours can be animated.
                if (effect !== 'STATIC')
                    this._hasColours = this._coloursSeen = true;
                if (parseInt(speed, 10) > 0)
                    this._speedSlider.set(parseInt(speed, 10) - 1);
            }
        }
        this._showSummary();
        this._showParts();
    }

    _showPanel() {
        if (this.panelDisplay === 'cpu-temp' && !isNaN(this._cpu))
            this.set_applet_label(this._cpu + '°C');
        else if (this.panelDisplay === 'fan-rpm' && !isNaN(this._fan1))
            this.set_applet_label(String(this._fan1));
        else
            this.set_applet_label('');

        let lines = ['Victus Control'];
        let mode = modeOf(this._fanMode);
        if (mode)
            lines.push(mode.does + (isNaN(this._fan1) ? '' : ', ' + this._fan1 + ' RPM'));
        if (!isNaN(this._cpu))
            lines.push('CPU ' + this._cpu + '°C');
        this.set_applet_tooltip(lines.join('\n'));
    }

    _showSummary() {
        let words = { '': 'Cool', warn: 'Warm', hot: 'Hot' };
        let judge = celsius => celsius >= HOT ? 'hot' : celsius >= WARM ? 'warn' : '';

        let tile = (key, value, note, level) => {
            let parts = this._tiles[key];
            parts.value.text = value;
            parts.note.text = note;
            setLevel(parts.tile, level || '');
        };
        let temperature = (key, celsius, missing) => {
            if (isNaN(celsius))
                tile(key, '–', missing);
            else
                tile(key, celsius + '°C', words[judge(celsius)], judge(celsius));
        };
        let fan = (key, rpm, max) => {
            if (isNaN(rpm))
                tile(key, '–', 'No reading');
            else
                tile(key, String(rpm), rpm === 0 ? 'Stopped' : 'RPM, ' + Math.min(100, Math.round(rpm * 100 / max)) + '%');
        };
        temperature('cpu', this._cpu, 'No reading');
        temperature('gpu', this._gpu, this._gpuAsleep ? 'Asleep' : 'No reading');
        fan('fan1', this._fan1, this._fanMaxRpm[0]);
        fan('fan2', this._fan2, this._fanMaxRpm[1]);

        let known = [this._cpu, this._gpu].filter(value => !isNaN(value));
        let mode = modeOf(this._fanMode);
        let detail = mode ? mode.does + '.' : '';
        this._helpMode = '';

        if (known.length === 0) {
            this._level = '';
            this._title.text = 'Temperature not available';
            if (isNaN(this._fan1) && isNaN(this._fan2))
                detail = "The service runs but cannot read this laptop's sensors. The hp-wmi driver may not be loaded.";
        } else {
            let hottest = Math.max.apply(null, known);
            let level = judge(hottest);
            // Three degrees of slack, so the verdict does not flicker at a limit.
            if (level !== this._level && hottest < (this._level === 'hot' ? HOT : WARM) && judge(hottest + 3) === this._level)
                level = this._level;
            this._level = level;
            this._title.text = words[level] + ': ' + hottest + '°C';

            if (level === 'hot' && this._fanMode === 'MAX') {
                detail += ' Closing demanding programs and keeping the vents clear helps.';
            } else if (level === 'hot' && this._fanMode) {
                if (this._fanMode === 'MANUAL' && this._fan1 < 0.6 * this._fanMaxRpm[0])
                    detail += ' That is slow for this heat.';
                if (this._fanSupport === 'SUPPORTED' && this._fanMode !== 'BETTER_AUTO')
                    this._helpMode = 'BETTER_AUTO';
                else if (this._fanSupport !== 'DISABLED')
                    this._helpMode = 'MAX';
            }
        }
        setText(this._detail, detail);
        setLevel(this._badge, this._level);
        this._heroIcon.icon_name = known.length === 0 || this._level === 'hot' ? 'dialog-warning-symbolic'
            : this._level === 'warn' ? 'weather-clear-symbolic' : 'object-select-symbolic';
        if (this._helpMode) {
            this._helpButton.textLabel.text = 'Switch to ' + modeOf(this._helpMode).label;
            this._helpButton.accessible_name = this._helpButton.textLabel.text;
        }
    }

    _showProblem(error) {
        let { title, text, command } = explain(error);
        if (this._connected !== false || this._title.text !== title)
            global.logError(UUID + ': ' + error);
        this._connected = false;
        this._needsProbe = true;
        this._helpMode = '';
        this._fan2Pending = false;

        this._title.text = title;
        setText(this._detail, text);
        this._command.text = command || '';
        this._heroIcon.icon_name = 'dialog-warning-symbolic';
        this._level = '';
        setLevel(this._badge, 'warn');
        this._showParts();

        this.set_applet_label('');
        this.set_applet_tooltip('Victus Control\n' + title);
    }

    // Poll quickly only while the menu is visible; the panel number does not
    // need a fast refresh and polling costs CPU on a laptop that already runs hot.
    _reschedule() {
        if (this._pollSource)
            GLib.source_remove(this._pollSource);
        this._pollSource = 0;
        if (this._destroyed)
            return;

        let seconds = this._menuOpen ? ACTIVE_POLL_SECONDS : (this.idlePollSeconds || 10);
        this._pollSource = GLib.timeout_add_seconds(GLib.PRIORITY_LOW, seconds, () => {
            this._refresh();
            return GLib.SOURCE_CONTINUE;
        });
    }

    on_applet_removed_from_panel() {
        // Removed before a slider had rested: its last position still counts.
        [this._fanSlider, this._kbdSlider, this._speedSlider].forEach(slider => slider.flush());
        this._destroyed = true;
        this._reschedule();
        if (this._copiedTimer)
            GLib.source_remove(this._copiedTimer);
        this._copiedTimer = 0;
        this._backend.close();
        if (this.settings)
            this.settings.finalize();
    }
}

function main(metadata, orientation, panelHeight, instanceId) {
    return new VictusApplet(metadata, orientation, panelHeight, instanceId);
}
