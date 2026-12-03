// Brightness slider for RACERTECH USB screens in GNOME's quick settings.
// GNOME's own slider only drives laptop panels, and ddcutil won't use evdi's I2C buses, so this
// talks to racerd's control socket (see racerd.c, control_thread). Same layout as GNOME's
// brightness item: one slider for all USB screens, plus a menu with one per screen.

import Clutter from 'gi://Clutter';
import GLib from 'gi://GLib';
import GObject from 'gi://GObject';
import Gio from 'gi://Gio';
import St from 'gi://St';

import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as PopupMenu from 'resource:///org/gnome/shell/ui/popupMenu.js';
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';
import {QuickSlider, SystemIndicator} from 'resource:///org/gnome/shell/ui/quickSettings.js';
import {Slider} from 'resource:///org/gnome/shell/ui/slider.js';

const SOCKET = '/run/racerd/control';
const REFRESH_SECONDS = 10;
const ICON = 'video-display-symbolic';
const TITLE = 'USB Screens';

Gio._promisify(Gio.SocketClient.prototype, 'connect_async');
Gio._promisify(Gio.OutputStream.prototype, 'write_all_async');
Gio._promisify(Gio.DataInputStream.prototype, 'read_line_async');

/* One request to racerd; resolves to the reply lines (without the closing "end"). */
async function ask(command) {
    const conn = await new Gio.SocketClient().connect_async(Gio.UnixSocketAddress.new(SOCKET), null);
    try {
        await conn.get_output_stream().write_all_async(
            new TextEncoder().encode(`${command}\n`), GLib.PRIORITY_DEFAULT, null);
        const input = new Gio.DataInputStream({base_stream: conn.get_input_stream()});
        const lines = [];
        for (;;) {
            const [line] = await input.read_line_async(GLib.PRIORITY_DEFAULT, null);
            if (line === null)
                break;
            const text = new TextDecoder().decode(line);
            if (text === 'end')
                break;
            lines.push(text);
        }
        return lines;
    } finally {
        conn.close(null);
    }
}

/* Screens left to right as arranged in Settings → Displays: [{port, brightness, connector}] */
async function listScreens() {
    const screens = (await ask('list'))
        .map(l => l.split(' '))
        .filter(p => p.length >= 3)
        .map(([port, b, connector, state]) => ({port, brightness: Number(b), connector, state}));
    const manager = global.backend.get_monitor_manager();
    const x = s => {
        const i = manager.get_monitor_for_connector(s.connector);
        return i >= 0 ? Main.layoutManager.monitors[i].x : Number.MAX_SAFE_INTEGER;
    };
    return screens.sort((a, b) => x(a) - x(b));
}

/* Sends "set <target> <value>" for a slider, always the latest value, never two at once. */
class Setter {
    constructor(target) {
        this.target = target;
        this._pending = null;
        this._busy = false;
    }

    set(value) {
        this._pending = value;
        if (!this._busy)
            this._run();
    }

    async _run() {
        this._busy = true;
        while (this._pending !== null) {
            const v = this._pending;
            this._pending = null;
            try {
                await ask(`set ${this.target} ${v}`);
            } catch (e) {
                console.warn(`racer-brightness: ${e.message}`);
            }
        }
        this._busy = false;
    }

    get busy() {
        return this._busy;
    }
}

/* Slider whose programmatic updates don't echo back as user changes. */
function connectSlider(slider, onChange) {
    slider.connect('notify::value', () => {
        if (!slider._racerBlock)
            onChange(Math.round(slider.value * 100));
    });
    slider.connect('drag-begin', () => (slider._racerDragging = true));
    slider.connect('drag-end', () => (slider._racerDragging = false));
}

function showValue(slider, percent) {
    if (percent < 0 || slider._racerDragging)
        return;
    slider._racerBlock = true;
    slider.value = percent / 100;
    slider._racerBlock = false;
}

const RacerBrightnessItem = GObject.registerClass(
class RacerBrightnessItem extends QuickSlider {
    _init() {
        super._init({
            iconName: ICON,
            iconLabel: TITLE,
            menuButtonAccessibleName: 'Open USB screen brightness menu',
            visible: false,
        });
        this.slider.accessible_name = `${TITLE} brightness`;
        this.menu.setHeader(ICON, TITLE, 'RACERTECH');
        this._section = new PopupMenu.PopupMenuSection();
        this.menu.addMenuItem(this._section);

        this._all = new Setter('all');
        connectSlider(this.slider, v => {
            this._all.set(v);
            for (const row of this._rows)
                showValue(row.slider, v);
        });
        this._rows = [];
        this._key = '';
    }

    update(screens) {
        this.visible = screens.length > 0;
        const key = screens.map(s => s.port).join(',');
        if (key !== this._key)
            this._rebuild(screens, key);
        if (this._all.busy || this._rows.some(r => r.setter.busy))
            return; // don't fight a slider that is being moved
        screens.forEach((s, i) => showValue(this._rows[i].slider, s.brightness));
        const known = screens.filter(s => s.brightness >= 0);
        if (known.length)
            showValue(this.slider, Math.round(known.reduce((a, s) => a + s.brightness, 0) / known.length));
    }

    _rebuild(screens, key) {
        this._key = key;
        this._section.removeAll();
        this._rows = screens.map((s, i) => {
            const name = screens.length === 2 ? ['Left screen', 'Right screen'][i] : `Screen ${i + 1}`;
            this._section.addMenuItem(new PopupMenu.PopupMenuItem(name, {reactive: false}));
            const slider = new Slider(0);
            slider.accessible_name = `${name} brightness`;
            const bin = new St.Bin({
                style_class: 'slider-bin',
                child: slider,
                reactive: true,
                can_focus: true,
                x_expand: true,
                y_align: Clutter.ActorAlign.CENTER,
            });
            const item = new PopupMenu.PopupBaseMenuItem({reactive: false});
            item.add_child(bin);
            this._section.addMenuItem(item);
            const setter = new Setter(s.port);
            connectSlider(slider, v => setter.set(v));
            return {slider, setter};
        });
        this.menuEnabled = screens.length > 1;
    }
});

const RacerIndicator = GObject.registerClass(
class RacerIndicator extends SystemIndicator {
    _init() {
        super._init();
        this._item = new RacerBrightnessItem();
        this.quickSettingsItems.push(this._item);
    }

    async refresh() {
        let screens = [];
        try {
            screens = await listScreens();
        } catch {
            // racerd not running or no socket: hide the slider
        }
        this._item.update(screens);
        // evdi hands racerd a screen's mode only at the desktop's next frame for it, and GNOME doesn't
        // redraw a screen where nothing changed, so after a restart or replug it could stay dark.
        // A screen turned off in Settings stays "waiting" for good: give up after a few nudges.
        this._nudges ??= new Map();
        for (const port of this._nudges.keys()) {
            if (!screens.some(s => s.port === port && s.state === 'waiting'))
                this._nudges.delete(port);
        }
        const stuck = screens.filter(s => s.state === 'waiting' && (this._nudges.get(s.port) ?? 0) < 5);
        stuck.forEach(s => this._nudges.set(s.port, (this._nudges.get(s.port) ?? 0) + 1));
        if (stuck.length) {
            global.stage.queue_redraw();
            this._wake ??= GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, 2, () => {
                this._wake = null;
                this.refresh();
                return GLib.SOURCE_REMOVE;
            });
        }
    }

    destroy() {
        if (this._wake)
            GLib.Source.remove(this._wake);
        super.destroy();
    }
});

export default class RacerBrightnessExtension extends Extension {
    enable() {
        this._indicator = new RacerIndicator();
        Main.panel.statusArea.quickSettings.addExternalIndicator(this._indicator, 2);
        this._indicator.refresh();
        this._timer = GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, REFRESH_SECONDS, () => {
            this._indicator.refresh();
            return GLib.SOURCE_CONTINUE;
        });
        Main.panel.statusArea.quickSettings.menu.connectObject('open-state-changed',
            (_menu, open) => open && this._indicator.refresh(), this);
    }

    disable() {
        Main.panel.statusArea.quickSettings.menu.disconnectObject(this);
        GLib.Source.remove(this._timer);
        this._timer = 0;
        this._indicator.quickSettingsItems.forEach(item => item.destroy());
        this._indicator.destroy();
        this._indicator = null;
    }
}
