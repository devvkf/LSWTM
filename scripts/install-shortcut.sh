#!/bin/sh
set -eu

PROGRAM=${0##*/}
ACTION=install
DRY_RUN=0

usage() {
    cat <<EOF
Usage: $PROGRAM [--install|--uninstall] [--dry-run] [--help]

Install or remove the LSWTM desktop entry and Ctrl+Shift+Esc shortcut.
Supported shortcut backends: XFCE, GNOME, and KDE Plasma.

Options:
  --install    Install the desktop entry and shortcut (default)
  --uninstall  Remove this install's desktop entry and shortcut
  --dry-run    Print actions without changing settings or files
  --help       Show this help
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --install) ACTION=install ;;
        --uninstall) ACTION=uninstall ;;
        --dry-run) DRY_RUN=1 ;;
        --help|-h) usage; exit 0 ;;
        *) printf '%s: unknown option: %s\n' "$PROGRAM" "$1" >&2; usage >&2; exit 2 ;;
    esac
    shift
done

say() { printf '%s\n' "$*"; }
run() {
    if [ "$DRY_RUN" -eq 1 ]; then
        printf 'DRY-RUN:'
        printf ' %s' "$@"
        printf '\n'
    else
        "$@"
    fi
}

DATA_HOME=${XDG_DATA_HOME:-"${HOME:?HOME is not set}/.local/share"}
CONFIG_HOME=${XDG_CONFIG_HOME:-"${HOME:?HOME is not set}/.config"}
DESKTOP_DIR=$DATA_HOME/applications
DESKTOP_FILE=$DESKTOP_DIR/lswtm.desktop

# Find the packaged desktop file, or allow running from a source checkout.
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SOURCE_DESKTOP=$SCRIPT_DIR/../data/lswtm.desktop
if [ ! -f "$SOURCE_DESKTOP" ]; then
    SOURCE_DESKTOP=$SCRIPT_DIR/../share/applications/lswtm.desktop
fi

DE=${XDG_CURRENT_DESKTOP:-}
case ":$(printf '%s' "$DE" | tr '[:upper:]' '[:lower:]'):" in
    *:xfce:*) BACKEND=xfce ;;
    *:gnome:*) BACKEND=gnome ;;
    *:kde:*|*:plasma:*) BACKEND=kde ;;
    *) BACKEND=unknown ;;
esac

# Match the command exactly so uninstall never removes a user's unrelated binding.
COMMAND=lswtm
XFCE_PATH='/commands/custom/<Primary><Shift>Escape'
GNOME_DIR=/org/gnome/settings-daemon/plugins/media-keys/custom-keybindings/lswtm/
GNOME_LIST=/org/gnome/settings-daemon/plugins/media-keys/custom-keybindings

if [ "$ACTION" = install ]; then
    if [ ! -f "$SOURCE_DESKTOP" ]; then
        printf '%s: cannot find lswtm.desktop (looked relative to %s)\n' "$PROGRAM" "$SCRIPT_DIR" >&2
        exit 1
    fi
    if [ ! -d "$DESKTOP_DIR" ]; then
        run mkdir -p "$DESKTOP_DIR"
    fi
    if [ -f "$DESKTOP_FILE" ]; then
        if cmp -s "$SOURCE_DESKTOP" "$DESKTOP_FILE"; then
            say "Desktop entry already installed at $DESKTOP_FILE"
        else
            printf '%s: refusing to overwrite existing file: %s\n' "$PROGRAM" "$DESKTOP_FILE" >&2
            exit 1
        fi
    else
        if [ "$DRY_RUN" -eq 1 ]; then
            say "DRY-RUN: install desktop entry to $DESKTOP_FILE"
        else
            install -m 0644 "$SOURCE_DESKTOP" "$DESKTOP_FILE"
            say "Installed desktop entry at $DESKTOP_FILE"
        fi
    fi
else
    if [ -f "$DESKTOP_FILE" ]; then
        if [ -f "$SOURCE_DESKTOP" ] && cmp -s "$SOURCE_DESKTOP" "$DESKTOP_FILE"; then
            if [ "$DRY_RUN" -eq 1 ]; then
                say "DRY-RUN: remove $DESKTOP_FILE"
            else
                rm -- "$DESKTOP_FILE"
                say "Removed $DESKTOP_FILE"
            fi
        else
            say "Existing desktop entry does not match this installer; leaving it unchanged."
        fi
    fi
fi

if [ "$ACTION" = uninstall ] && [ ! -f "$SOURCE_DESKTOP" ]; then
    say "Desktop entry source is unavailable; only the shortcut can be removed."
fi

CONFIG_HOME=${XDG_CONFIG_HOME:-"${HOME:?HOME is not set}/.config"}

case "$BACKEND" in
    xfce)
        if ! command -v xfconf-query >/dev/null 2>&1; then
            say "XFCE detected, but xfconf-query is unavailable; shortcut settings unchanged."
        else
            current=$(xfconf-query -c xfce4-keyboard-shortcuts -p "$XFCE_PATH" 2>/dev/null || true)
            if [ "$ACTION" = install ]; then
                if [ "$current" = "$COMMAND" ]; then
                    say "XFCE shortcut already points to $COMMAND"
                elif [ -n "$current" ]; then
                    say "XFCE shortcut is already assigned to '$current'; leaving it unchanged."
                else
                    run xfconf-query -c xfce4-keyboard-shortcuts -p "$XFCE_PATH" --create -t string -s "$COMMAND"
                    say "Configured XFCE Ctrl+Shift+Esc shortcut."
                fi
            elif [ "$current" = "$COMMAND" ]; then
                run xfconf-query -c xfce4-keyboard-shortcuts -p "$XFCE_PATH" --reset
                say "Removed LSWTM's XFCE shortcut."
            else
                say "No LSWTM XFCE shortcut to remove; settings unchanged."
            fi
        fi
        ;;
    gnome)
        if ! command -v gsettings >/dev/null 2>&1; then
            say "GNOME detected, but gsettings is unavailable; shortcut settings unchanged."
        elif ! gsettings list-schemas | grep -qx org.gnome.settings-daemon.plugins.media-keys; then
            say "GNOME custom-shortcut schema is unavailable; shortcut settings unchanged."
        else
            current_list=$(gsettings get org.gnome.settings-daemon.plugins.media-keys custom-keybindings)
            current_name=$(gsettings get org.gnome.settings-daemon.plugins.media-keys.custom-keybinding:"$GNOME_DIR" name 2>/dev/null || true)
            current_command=$(gsettings get org.gnome.settings-daemon.plugins.media-keys.custom-keybinding:"$GNOME_DIR" command 2>/dev/null || true)
            if [ "$ACTION" = install ]; then
                if [ "$current_name" = "'LSWTM'" ] && [ "$current_command" = "'lswtm'" ]; then
                    say "GNOME shortcut already configured."
                elif [ -n "$current_name" ] || [ -n "$current_command" ]; then
                    say "GNOME LSWTM shortcut path is occupied; leaving it unchanged."
                elif printf '%s' "$current_list" | grep -Fq "$GNOME_DIR"; then
                    say "GNOME shortcut path is already listed but does not belong to LSWTM; leaving it unchanged."
                else
                    current_list=$(printf '%s' "$current_list" | sed 's/^@as //')
                    if [ "$current_list" = '[]' ]; then
                        new_list="['$GNOME_DIR']"
                    else
                        new_list=$(printf '%s' "$current_list" | sed "s/]$/, '$GNOME_DIR']/")
                    fi
                    run gsettings set org.gnome.settings-daemon.plugins.media-keys custom-keybindings "$new_list"
                    run gsettings set org.gnome.settings-daemon.plugins.media-keys.custom-keybinding:"$GNOME_DIR" name "LSWTM"
                    run gsettings set org.gnome.settings-daemon.plugins.media-keys.custom-keybinding:"$GNOME_DIR" command "$COMMAND"
                    run gsettings set org.gnome.settings-daemon.plugins.media-keys.custom-keybinding:"$GNOME_DIR" binding '<Control><Shift>Escape'
                    say "Configured GNOME Ctrl+Shift+Esc shortcut."
                fi
            elif [ "$current_name" = "'LSWTM'" ] && [ "$current_command" = "'lswtm'" ]; then
                new_list=$(printf '%s' "$current_list" | sed "s/, '$GNOME_DIR'//; s/'$GNOME_DIR', //; s/'$GNOME_DIR'//")
                run gsettings set org.gnome.settings-daemon.plugins.media-keys custom-keybindings "$new_list"
                say "Removed LSWTM from GNOME custom shortcuts."
            else
                say "No LSWTM GNOME shortcut to remove; settings unchanged."
            fi
        fi
        ;;
    kde)
        KDE_TOOL=
        if command -v kwriteconfig6 >/dev/null 2>&1; then KDE_TOOL=kwriteconfig6
        elif command -v kwriteconfig5 >/dev/null 2>&1; then KDE_TOOL=kwriteconfig5
        fi
        if [ -z "$KDE_TOOL" ]; then
            say "KDE Plasma detected, but kwriteconfig is unavailable; shortcut settings unchanged."
        else
            CONFIG_FILE=${XDG_CONFIG_HOME:-"${HOME:?HOME is not set}/.config"}/kglobalshortcutsrc
            # KGlobalAccel stores the LSWTM desktop action under its desktop-file group.
            existing=$(grep -A20 '^\[lswtm\.desktop\]$' "$CONFIG_FILE" 2>/dev/null | grep '^_launch=' | head -n 1 | cut -d= -f2- || true)
            if [ "$ACTION" = install ]; then
                if [ "$existing" = 'Ctrl+Shift+Esc,none,Launch LSWTM' ]; then
                    say "KDE shortcut already configured."
                elif [ -n "$existing" ]; then
                    say "KDE LSWTM action already has a shortcut; leaving it unchanged."
                else
                    run "$KDE_TOOL" --file kglobalshortcutsrc --group lswtm.desktop --key _launch 'Ctrl+Shift+Esc,none,Launch LSWTM'
                    say "Configured KDE shortcut. It may require logging out and back in to take effect."
                fi
            elif [ "$existing" = 'Ctrl+Shift+Esc,none,Launch LSWTM' ]; then
                run "$KDE_TOOL" --file kglobalshortcutsrc --group lswtm.desktop --key _launch ',,Launch LSWTM'
                say "Reset LSWTM's KDE shortcut. It may require logging out and back in to take effect."
            else
                say "No LSWTM KDE shortcut to remove; settings unchanged."
            fi
        fi
        ;;
    *)
        say "Desktop environment not recognized (XDG_CURRENT_DESKTOP='$DE'); installed the desktop entry only."
        ;;
esac

if [ "$ACTION" = install ]; then
    say "The shortcut command is '$COMMAND'. A desktop-shell reload or re-login may be needed for changes to appear."
fi
