# wayfire-xfce-decor

`wayfire-xfce-decor` is a standalone Wayfire plugin that draws server-side
window decorations using the current Xfce/xfwm4 decoration theme.

It is intended for Xfce-on-Wayfire sessions where windows should look and
behave close to xfwm4, including xfwm4 titlebar pixmaps, title fonts, app
icons, button layout, maximized-border settings, and the usual titlebar window
menu actions.

## Features

- Loads xfwm4 decoration assets from the current Xfce theme.
- Tracks Xfce Appearance changes through Xfconf and GSettings.
- Supports theme family fallbacks for themes such as Yaru accent variants.
- Uses xfwm4-style titlebar buttons and button fallback rules.
- Shows app icons in the menu button when enabled in Xfwm4 settings.
- Respects xfwm4 `borderless_maximize` and `titleless_maximize`.
- Provides a right-click titlebar window menu implemented as a Wayfire scene
  node.
- Does not link GTK or create GTK windows inside the compositor process.

## Requirements

- Wayfire 0.11 or newer development files
- Meson and Ninja
- C++17 compiler
- Cairo
- Pango and PangoCairo
- GIO / GLib
- gdk-pixbuf
- libxfconf

On many distributions the package names are similar to:

```sh
wayfire-dev meson ninja-build libcairo2-dev libpango1.0-dev \
libgdk-pixbuf-2.0-dev libglib2.0-dev libxfconf-0-dev
```

Package names vary by distribution.

## Build

```sh
meson setup build
meson compile -C build
```

## Install

Install the plugin and metadata into Wayfire's plugin directories:

```sh
sudo meson install -C build
```

This places the module, metadata, and WCM icon in the locations reported by
Wayfire's pkg-config files. To install into a system prefix, configure the
build with `meson setup -Dprefix=/usr build` first.

Alternatively, copy the files manually:

```sh
sudo cp build/src/libxfce-decor.so /usr/lib/wayfire/libxfce-decor.so
sudo cp metadata/xfce-decor.xml /usr/share/wayfire/metadata/xfce-decor.xml
sudo cp metadata/icons/plugin-xfce-decor.svg /usr/share/wcm/icons/plugin-xfce-decor.svg
```

If your distribution uses different Wayfire plugin paths, check:

```sh
pkg-config --variable=plugindir wayfire
pkg-config --variable=metadatadir wayfire
```

Restart Wayfire after installing or updating the plugin. Replacing the `.so`
does not update a module that is already loaded by the compositor.

The optional WCM icon follows Wayfire Config Manager's `plugin-<name>.svg`
naming convention. If WCM is installed somewhere other than `/usr/share/wcm`,
copy `metadata/icons/plugin-xfce-decor.svg` to that installation's `icons/`
directory.

## Enable

Enable `xfce-decor` in your Wayfire configuration and do not enable Wayfire's
built-in `decoration` plugin at the same time.

Example:

```ini
[core]
plugins = ... xfce-decor ...
```

Remove `decoration` from the same plugin list if it is present.

## Configuration

The plugin metadata exposes these options:

```ini
[xfce-decor]
ignore_views = none
forced_views = none
fallback_theme = Default
reload_on_xfconf_change = true
force_app_icon = false
sync_style_with_theme = false
```

- `ignore_views`: Wayfire view matcher for windows that should not be decorated.
- `forced_views`: Wayfire view matcher for windows that should be decorated even
  if the client asks otherwise.
- `fallback_theme`: xfwm4 theme name to use when no matching configured theme can
  be loaded.
- `reload_on_xfconf_change`: reload theme data when Xfce/Xfconf settings change.
- `force_app_icon`: always attempt to draw the app icon in the titlebar
  menu button, even when xfwm4 `show_app_icon` is disabled. This option reloads
  decorations when changed; it does not require a Wayfire restart after the
  updated plugin is already loaded.
- `sync_style_with_theme`: when `false` (default), decorations use the Window
  Manager Style theme (`xfwm4 /general/theme`) directly. When `true`, the
  decoration theme is derived from the system-wide GTK/Appearance theme using
  family fallbacks (for example `Yaru-olive-dark` -> `Yaru-dark` -> `Yaru`).
  This option reloads decorations when changed.

## Xfce Settings Used

The plugin reads both Xfconf and GSettings, because Xfce-on-Wayland sessions may
expose settings through either path.

Theme and icon settings:

```sh
xfconf-query -c xfwm4 -p /general/theme
xfconf-query -c xsettings -p /Net/ThemeName
xfconf-query -c xsettings -p /Net/IconThemeName
gsettings get org.gnome.desktop.interface gtk-theme
gsettings get org.gnome.desktop.interface icon-theme
```

Font and decoration settings:

```sh
xfconf-query -c xfwm4 -p /general/title_font
xfconf-query -c xsettings -p /Gtk/FontName
gsettings get org.gnome.desktop.interface font-name
xfconf-query -c xfwm4 -p /general/show_app_icon
xfconf-query -c xfwm4 -p /general/borderless_maximize
xfconf-query -c xfwm4 -p /general/titleless_maximize
```

The titlebar font follows xfwm4 `title_font`. The right-click menu font follows
the GTK/Xfce interface font.

## Theme Matching

Decoration pixmaps come from xfwm4 theme directories, for example:

```text
/usr/share/themes/Arc-Darker/xfwm4
/usr/share/themes/Yaru-dark/xfwm4
```

The plugin tries to choose a matching xfwm4 theme from the current GTK theme.
For example, a GTK theme such as `Yaru-olive-dark` may not provide its own
`xfwm4/` directory, so the plugin can fall back to `Yaru-dark` or `Yaru`.

If no suitable theme is found, `fallback_theme` is used, then the plugin falls
back to default xfwm4 assets.

## Titlebar Menu

Right-click the titlebar, or click the app-icon/menu button, to open the window
menu.

Supported actions include:

- Maximize / Unmaximize
- Minimize
- Move
- Resize
- Always on Top / Same as Other Windows
- Send to Back
- Fullscreen / Unfullscreen
- Always on Visible Workspace
- Move to Workspace
- Close

Some xfwm4 menu items are intentionally not implemented. In particular,
roll-up/shade is not a native Wayfire window state.

## GTK Note

This plugin intentionally does not create native GTK menus or GTK windows.
Wayfire plugins run inside the compositor process, and initializing GTK/GDK
there can interfere with Wayland connections, event loops, grabs, and focus.

The titlebar menu is rendered by Wayfire using Cairo/Pango and theme-derived
colors. It is designed to look close to the current theme without embedding GTK
UI in the compositor.

## Troubleshooting

### The plugin does not load

Check that the plugin and metadata were installed where Wayfire expects:

```sh
pkg-config --variable=plugindir wayfire
pkg-config --variable=metadatadir wayfire
ls /usr/lib/wayfire/libxfce-decor.so
ls /usr/share/wayfire/metadata/xfce-decor.xml
ls /usr/share/wcm/icons/plugin-xfce-decor.svg
```

Check runtime dependencies:

```sh
ldd /usr/lib/wayfire/libxfce-decor.so
```

### Decorations do not change after changing Xfce Appearance

Make sure `reload_on_xfconf_change` is true and restart Wayfire after installing
a new plugin build. Some GTK themes do not have a matching xfwm4 decoration
theme, so pixmaps may fall back to a related family theme.

Useful checks:

```sh
xfconf-query -c xfwm4 -p /general/theme
xfconf-query -c xsettings -p /Net/ThemeName
find /usr/share/themes -maxdepth 2 -path '*/xfwm4' | sort
```

### Decorations conflict with another plugin

Do not run Wayfire's built-in `decoration` plugin at the same time as
`xfce-decor`.

### Logs

Depending on how Wayfire is launched, plugin logs may appear in the user journal:

```sh
journalctl --user -b --no-pager | rg 'xfce-decor'
```

## Development

The standalone source lives in:

```text
src/xfce-decor.cpp
```

Build after changes:

```sh
meson compile -C build
```

If you also keep an in-tree Wayfire copy, sync the source manually:

```sh
cp src/xfce-decor.cpp /path/to/wayfire/plugins/xfce-decor/xfce-decor.cpp
```

Then rebuild and reinstall the standalone plugin.
