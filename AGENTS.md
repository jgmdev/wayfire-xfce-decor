# AGENTS.md

Guidance for agents working on `wayfire-xfce-decor`, a standalone Wayfire plugin
that renders Xfce/xfwm4-style server-side window decorations.

## Project Shape

- Installed plugin: `/usr/lib/wayfire/libxfce-decor.so`
- Wayfire Config Manager icon: `/usr/share/wcm/icons/plugin-xfce-decor.svg`
- Primary source file: `src/xfce-decor.cpp`

## Wayfire API

To check current wayfire API you can access `../wayfire`, clone
https://github.com/WayfireWM/wayfire if missing or inspect system installed
wayfire headers.

## Build And Install

Build standalone:

```sh
meson setup -Dprefix=/usr build
meson compile -C build
```

Install directly:

```sh
sudo cp \
  build/src/libxfce-decor.so \
  /usr/lib/wayfire/libxfce-decor.so
sudo cp \
  metadata/xfce-decor.xml \
  /usr/share/wayfire/metadata/xfce-decor.xml
sudo cp \
  metadata/icons/plugin-xfce-decor.svg \
  /usr/share/wcm/icons/plugin-xfce-decor.svg
```

Install with meson:

```sh
sudo meson install -C build
```

Verify install:

```sh
cmp -s build/src/libxfce-decor.so \
  /usr/lib/wayfire/libxfce-decor.so
echo $?
```

`0` means the installed module matches the standalone build.

Wayfire Config Manager uses its own plugin icons from `/usr/share/wcm/icons`.
The naming convention is `plugin-<plugin-name>.svg`; for this plugin install
`metadata/icons/plugin-xfce-decor.svg` as `plugin-xfce-decor.svg`. The Wayfire
metadata XML does not need a separate icon field for WCM's current lookup path.

Check dependencies:

```sh
ldd /usr/lib/wayfire/libxfce-decor.so | rg 'gtk|gdk-|gio|xfconf|gdk_pixbuf|cairo|pango'
```

The plugin must not link GTK. Current intentional dependencies include Cairo,
Pango/PangoCairo, libxfconf, GIO, and gdk-pixbuf.

## Critical Safety Notes

- Do not initialize GTK inside Wayfire. A previous GTK-based attempt froze the entire session.
- Do not create a native `GtkMenu`, `GtkPopover`, `GtkWindow`, or any other GTK UI object in the compositor plugin. Wayfire decorations are scene nodes, not GTK widgets, and native GTK popups need a GTK parent surface, GDK event handling, grabs, and a client-side Wayland connection inside the compositor process.
- GTK may be considered only as a style-data source after explicit review. The current preferred path is GTK-free parsing and cached theme data.
- GIO/GSettings is acceptable for reading theme settings; it does not initialize a GUI toolkit.
- Avoid long-running or blocking theme scans on render paths. Theme and icon lookups should happen during theme reload or icon reload, not per frame.
- Restart Wayfire after installing a new plugin `.so`; replacing the file does not update the already-loaded module.
- The user prefers direct install over atomic temp-file replacement. The old crash was caused by bad code, not by direct replacement.

## Settings Sources

The plugin reads both Xfconf and GSettings:

- Xfconf GTK theme: `xsettings:/Net/ThemeName`
- GSettings GTK theme: `org.gnome.desktop.interface gtk-theme`
- Xfconf icon theme: `xsettings:/Net/IconThemeName`
- GSettings icon theme: `org.gnome.desktop.interface icon-theme`
- Xfconf interface font: `xsettings:/Gtk/FontName`
- GSettings interface font: `org.gnome.desktop.interface font-name`
- Xfwm4 decoration theme: `xfwm4:/general/theme`
- Xfwm4 app icon setting: `xfwm4:/general/show_app_icon`
- Xfwm4 title font: `xfwm4:/general/title_font`
- Xfwm4 maximized-frame options: `xfwm4:/general/borderless_maximize` and `xfwm4:/general/titleless_maximize`

Observed behavior:

- Wayfire, `xfce4-appearance-settings`, and `xfconfd` can share the same DBus session (`/run/user/1000/bus`) even under Wayland.
- Wayfire runs no GLib main loop, so an `XfconfChannel`'s local cache is never refreshed by the DBus `property-changed` signal: `xfconf_channel_get_*` keeps returning the value read when the channel was created until the GLib context is iterated. The theme poll timer pumps `g_main_context_iteration` before reading (`pump_glib_events`) so xfconf-backed options like `borderless_maximize`/`titleless_maximize` apply live instead of only after a compositor restart.
- In Xfce Appearance, selecting a GTK theme does not always update `xfwm4:/general/theme`.
- The "Set matching Xfwm4 theme if there is one" option only works if a matching theme has an `xfwm4/` directory.
- Accent variants such as `Yaru-olive-dark` may not have matching xfwm4 assets. When `sync_style_with_theme` is enabled, the plugin maps them to available family themes such as `Yaru-dark` or `Yaru`. By default (`sync_style_with_theme=false`) the configured `xfwm4:/general/theme` is used directly instead.

Useful live checks:

```sh
xfconf-query -c xfwm4 -p /general/theme
xfconf-query -c xfwm4 -p /general/show_app_icon
xfconf-query -c xsettings -p /Net/ThemeName
xfconf-query -c xsettings -p /Net/IconThemeName
xfconf-query -c xsettings -p /Gtk/FontName
xfconf-query -c xfwm4 -p /general/title_font
xfconf-query -c xfwm4 -p /general/borderless_maximize
xfconf-query -c xfwm4 -p /general/titleless_maximize
gsettings get org.gnome.desktop.interface gtk-theme
gsettings get org.gnome.desktop.interface icon-theme
gsettings get org.gnome.desktop.interface font-name
```

## Theme Selection Rules

By default the plugin honors the configured Window Manager Style theme. The
GTK-derived candidates only apply when `xfce-decor/sync_style_with_theme` is
enabled. Candidate order:

1. Only when `sync_style_with_theme` is enabled: derive xfwm4 candidates from the
   current GTK theme.
   - Exact GTK theme name first, for example `Yaru-olive-dark`.
   - If it ends with `-dark`, try the family dark theme, for example `Yaru-dark`.
   - Try the family base theme, for example `Yaru`.
2. Try configured `xfwm4:/general/theme` (this is the default starting point).
3. Try configured plugin fallback theme.
4. Try `Default-xhdpi` on HiDPI.
5. Try `Default`.

The plugin logs selected theme details with messages like:

```text
xfce-decor: xfwm theme configured=Arc-Darker gtk=Yaru-olive-dark selected=Yaru-dark dir=...
```

If logs do not appear, Wayfire may be filtering debug logs. Use warning-level logs for temporary diagnostics.

## Xfwm4 Rendering Behavior To Preserve

Important xfwm4 behaviors validated against `../xfwm4` (if not present can be
cloned from https://gitlab.xfce.org/xfce/xfwm4 repository):

- `frameDecorationTop()` is the full title pixmap height, usually `title-3-active` unless `title-active-stretch` exists.
- `frameTop()` is `frameDecorationTop() - frameBorderTop()`.
- `frameBorderTop()` (the titlebar clip) is `frame_border_top` **only** when the window is maximized with `borderless_maximize`; it is `0` for normal and non-borderless windows. This matches xfwm4 `frameBorderTop()` (frame.c) and xfwl `frame_metrics()` (`top_clip`). Clipping `frame_border_top` on normal windows truncates the titlebar (visible on `frame_border_top > 0` themes such as Arc family = 4 and Default = 5/6/9).
- The full title source pixmap is still painted; it is shifted/clipped by the clip above, not scaled shorter.
- Buttons and title text are positioned relative to the full decoration-top height, then shifted by `-clip`.
- In maximized `borderless_maximize`, xfwm4 hides side/bottom borders and corner windows. The plugin should paint only the titlebar area.
- Do not draw top-left/top-right corners in maximized `borderless_maximize`.
- For non-maximized windows, paint top corners, titlebar, side borders, bottom corners, and bottom border.

Another point of reference for decoration rendering using a wayland code path
is `../xfwl`, if not present can be cloned from https://gitlab.xfce.org/xfce/xfwl
repository. This is the new xfce4 wayland compositor that integrates code for
window decorations.

## Button Pixmap Rules

Use xfwm4-style fallback for buttons:

- Maximize button on maximized windows:
  - Try `maximize-toggled-{active,inactive,prelight,pressed}`.
  - If missing, fall back to `maximize-{state}`.
- Themes such as Arc/Arc-Darker do not provide `maximize-toggled-*`, so the normal maximize pixmap must remain visible when maximized.
- Themes such as Yaru/Yaru-dark provide `maximize-toggled-*`, so they should show the restore/unmaximize pixmap.
- Apply the same resolved button image for both layout sizing and painting.

Menu/app icon behavior:

- Respect `xfwm4:/general/show_app_icon`.
- Wayfire option `xfce-decor/force_app_icon=true` overrides `show_app_icon=false` and always attempts to draw the application icon.
- `force_app_icon` has an option callback and should call `reload_theme()` when changed, so it does not require a compositor restart after the updated plugin is loaded.
- `force_app_icon` only forces icon lookup/drawing; if lookup fails, do not invent a placeholder icon.
- Request app icon size from `min(menu-active.width, menu-active.height, visible_titlebar_height() - 12)`. The visible-titlebar cap gives about 6 px top/bottom padding and avoids oversized icons when the menu pixmap is taller than the clipped decoration height. It must not depend on `top_margin()` because the first rebuild for new windows runs before the node offset is current.
- Find app icons through desktop file lookup, then icon theme lookup.

## Context Menu

The titlebar context menu is implemented inside `src/xfce-decor.cpp` as a Wayfire scene node plus an `input_grab_t`, not as GTK UI.

Open paths:

- Right-click on the titlebar opens the menu.
- Left-click or right-click on the xfwm4 menu/app-icon button opens the menu.
- Right-click on side or bottom resize borders must not open the menu.

Dismiss paths:

- Outside click closes the menu.
- Escape closes the menu.
- Selecting an item closes the menu before executing the action.
- Theme reload and decoration destruction close the menu to avoid stale scene nodes and stale input grabs.

Implemented menu actions:

- Maximize/Unmaximize: `default_wm->tile_request()`
- Minimize: `default_wm->minimize_request()`
- Move: `default_wm->move_request()`
- Resize: `default_wm->resize_request()` with bottom-right edges
- Always on Top/Same as Other Windows: emit `wf::wm_actions_set_above_state_signal`
- Send to Back: reorders the view root within its `floating_inner_node_t`, matching Wayfire `wm-actions` behavior
- Fullscreen/Unfullscreen: `default_wm->fullscreen_request()`
- Always on Visible Workspace: `view->set_sticky()`
- Move to Workspace N: `workspace_set_t::move_to_workspace()`
- Close: `view->close()`

Unsupported xfwm4 actions are intentionally omitted:

- Roll Window Up / shade is not a native Wayfire state. Implementing it would require a separate custom hidden-client/titlebar-only mode.
- Always Below is not currently implemented as a persistent Wayfire state here.

Context menu typography:

- Menu font follows the current interface font.
- Read order is GSettings `org.gnome.desktop.interface font-name`, then Xfconf `xsettings:/Gtk/FontName`, then fallback `Sans 11`.
- This is separate from the titlebar font, which follows xfwm4 `title_font`.
- Font changes are included in the existing theme polling/reload path, so newly opened menus pick up font changes.

Context menu colors:

- Current menu colors come from the plugin's resolved theme palette, not from GTK-rendered widgets.
- Background: `active_hilight_2`
- Border/separators: `active_shadow_2`
- Normal text: `active_text_color_2`
- Disabled text: `inactive_text_color_2`
- Hover/selected row: `active_hilight_1`
- Hover/selected text: `active_text_color`
- Better GTK menu color fidelity is future work. Prefer improving GTK CSS variable parsing or cached style data before considering a GTK dependency.

## Known Theme Details

Arc/Arc-Darker:

- `frame_border_top=4`
- `title-3-active.png` is `5x28`
- `top-left-active.png` and `top-right-active.png` are `4x28`
- No `maximize-toggled-*` files
- Maximized gap behind the titlebar means `frame_border_top` is probably being subtracted twice or the title pixmap is shifted/clipped incorrectly.

Yaru/Yaru-dark:

- `frame_border_top` is effectively `0`
- `title-3-active.png` is `2x36`
- `top-left-active.png` and `top-right-active.png` are `8x36`
- Has `maximize-toggled-*`
- Often masks top-padding bugs because no `frame_border_top` subtraction is needed.

Accent variants:

- `Yaru-olive-dark` may exist as a GTK/icon theme but may lack `/usr/share/themes/Yaru-olive-dark/xfwm4`.
- Map accent variants to closest xfwm4 family theme instead of assuming exact asset directories exist.

## Debugging Workflow

Check current settings:

```sh
xfconf-query -c xfwm4 -lv
xfconf-query -c xsettings -lv
gsettings get org.gnome.desktop.interface gtk-theme
gsettings get org.gnome.desktop.interface icon-theme
gsettings get org.gnome.desktop.interface font-name
```

Check available xfwm4 themes:

```sh
find /usr/share/themes -maxdepth 2 -path '*/xfwm4' | sed 's#/usr/share/themes/##;s#/xfwm4##' | sort
```

Inspect pixmap dimensions:

```sh
identify /usr/share/themes/Arc-Darker/xfwm4/title-3-active.png \
  /usr/share/themes/Arc-Darker/xfwm4/top-left-active.png \
  /usr/share/themes/Arc-Darker/xfwm4/maximize-active.png
```

Inspect Wayfire logs:

```sh
journalctl --user -b --no-pager | rg 'xfce-decor'
```

If no logs appear, Wayfire may not route plugin logs to the user journal in the current launch mode.

## Common Failure Patterns

- Whole session freeze: likely GTK initialization or another unsafe compositor-side library action.
- Theme colors change but pixmaps remain old: `xfwm4:/general/theme` did not change, or the selected GTK theme has no matching `xfwm4/` directory.
- Maximize button disappears: theme lacks `maximize-toggled-*` and fallback to `maximize-*` is missing.
- Wallpaper visible behind maximized Arc titlebar: `frame_border_top` is being subtracted twice or titlebar painting is shifted incorrectly.
- Borders appear offset from the client: decoration margins and painted frame dimensions disagree.
- V-resize cursor over titlebar: top resize hit-testing is too broad; titlebar drag/button areas must not be classified as vertical resize except on the actual top resize strip.

## Coding Style Notes

- Prefer focused patches in `src/xfce-decor.cpp`; keep standalone and in-tree copies synchronized.
- Use existing Wayfire APIs and plugin patterns; do not introduce new plugin framework abstractions.
- Keep comments short and only where they explain xfwm4 compatibility behavior.
- Avoid unrelated formatting churn.
- After changing behavior, always build the standalone plugin before installing. Also build the in-tree copy when the local Wayfire build setup is healthy.
