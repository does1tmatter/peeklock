import * as Main from 'resource:///org/gnome/shell/ui/main.js';

export default class {
    enable() {
        if (Main.layoutManager._startingUp)
            Main.layoutManager.connect('startup-complete', () => Main.overview.hide());
        else
            Main.overview.hide();
    }

    disable() {}
}
