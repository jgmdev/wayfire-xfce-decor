// SPDX-License-Identifier: MIT
// Copyright (c) 2026 jgmdev <jgmdev@gmail.com>

#include <wayfire/core.hpp>
#include <wayfire/debug.hpp>
#include <wayfire/geometry.hpp>
#include <wayfire/matcher.hpp>
#include <wayfire/nonstd/wlroots-full.hpp>
#include <wayfire/output.hpp>
#include <wayfire/output-layout.hpp>
#include <wayfire/plugin.hpp>
#include <wayfire/plugins/common/cairo-util.hpp>
#include <wayfire/plugins/common/input-grab.hpp>
#include <wayfire/plugins/wm-actions-signals.hpp>
#include <wayfire/scene-input.hpp>
#include <wayfire/scene-operations.hpp>
#include <wayfire/scene-render.hpp>
#include <wayfire/signal-definitions.hpp>
#include <wayfire/toplevel-view.hpp>
#include <wayfire/toplevel.hpp>
#include <wayfire/txn/transaction-manager.hpp>
#include <wayfire/view.hpp>
#include <wayfire/view-helpers.hpp>
#include <wayfire/window-manager.hpp>
#include <wayfire/workarea.hpp>
#include <wayfire/workspace-set.hpp>

#include <cairo.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>
#include <linux/input-event-codes.h>
#include <pango/pangocairo.h>
#include <xfconf/xfconf.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace wf
{
namespace xfce_decor
{
static constexpr const char *XFWM4_CHANNEL = "xfwm4";
static constexpr const char *DEFAULT_THEME = "Default";
static constexpr const char *DEFAULT_HDPI_THEME = "Default-xhdpi";
static constexpr int MIN_RESIZE_HANDLE = 5;

static std::string trim(std::string s)
{
    auto not_space = [] (unsigned char c) { return !std::isspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    return s;
}

static std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
        [] (unsigned char c) { return std::tolower(c); });
    return s;
}

static bool file_exists(const std::string& path)
{
    std::ifstream f(path);
    return f.good();
}

static bool dir_exists(const std::string& path)
{
    return g_file_test(path.c_str(), G_FILE_TEST_IS_DIR);
}

static std::vector<std::string> split_words(const std::string& value)
{
    std::stringstream ss(value);
    std::vector<std::string> result;
    std::string word;
    while (ss >> word)
    {
        result.push_back(word);
    }

    return result;
}

static std::optional<wf::color_t> parse_color(std::string value)
{
    value = trim(value);
    if (value.empty())
    {
        return {};
    }

    if (value[0] == '#')
    {
        const auto hex = value.substr(1);
        if ((hex.size() != 3) && (hex.size() != 6) && (hex.size() != 8))
        {
            return {};
        }

        auto byte_from_hex = [&] (size_t off) -> int
        {
            if (hex.size() == 3)
            {
                std::string pair{hex[off], hex[off]};
                return std::strtol(pair.c_str(), nullptr, 16);
            }

            return std::strtol(hex.substr(off, 2).c_str(), nullptr, 16);
        };

        const size_t step = hex.size() == 3 ? 1 : 2;
        int r = byte_from_hex(0);
        int g = byte_from_hex(step);
        int b = byte_from_hex(2 * step);
        int a = hex.size() == 8 ? byte_from_hex(6) : 255;
        return wf::color_t{r / 255.0, g / 255.0, b / 255.0, a / 255.0};
    }

    std::stringstream ss(value);
    double r, g, b, a = 1.0;
    if (ss >> r >> g >> b)
    {
        ss >> a;
        return wf::color_t{r, g, b, a};
    }

    return {};
}

static void set_cairo_color(cairo_t *cr, const wf::color_t& color)
{
    cairo_set_source_rgba(cr, color.r, color.g, color.b, color.a);
}

static wf::color_t shade_color(wf::color_t color, double factor)
{
    color.r = std::clamp(color.r * factor, 0.0, 1.0);
    color.g = std::clamp(color.g * factor, 0.0, 1.0);
    color.b = std::clamp(color.b * factor, 0.0, 1.0);
    return color;
}

static std::string color_to_hex(const wf::color_t& color)
{
    auto channel = [] (double v)
    {
        return std::clamp((int)std::round(v * 255.0), 0, 255);
    };

    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "#%02x%02x%02x",
        channel(color.r), channel(color.g), channel(color.b));
    return buffer;
}

static std::string unquote(std::string value)
{
    value = trim(value);
    if ((value.size() >= 2) &&
        (((value.front() == '"') && (value.back() == '"')) ||
         ((value.front() == '\'') && (value.back() == '\''))))
    {
        return value.substr(1, value.size() - 2);
    }

    return value;
}

static std::optional<std::string> xfconf_string(const char *channel_name,
    const char *property, const char *fallback = nullptr)
{
    GError *error = nullptr;
    if (!xfconf_init(&error))
    {
        if (error)
        {
            g_error_free(error);
        }

        return fallback ? std::optional<std::string>{fallback} : std::nullopt;
    }

    auto channel = xfconf_channel_get(channel_name);
    if (!channel)
    {
        return fallback ? std::optional<std::string>{fallback} : std::nullopt;
    }

    gchar *str = xfconf_channel_get_string(channel, property, fallback);
    if (!str)
    {
        return {};
    }

    std::string result = str;
    g_free(str);
    return result;
}

static std::optional<std::string> gsettings_string(const char *schema_id,
    const char *key)
{
    auto source = g_settings_schema_source_get_default();
    if (!source)
    {
        return {};
    }

    auto schema = g_settings_schema_source_lookup(source, schema_id, TRUE);
    if (!schema)
    {
        return {};
    }

    if (!g_settings_schema_has_key(schema, key))
    {
        g_settings_schema_unref(schema);
        return {};
    }

    auto settings = g_settings_new(schema_id);
    gchar *value = g_settings_get_string(settings, key);
    std::optional<std::string> result;
    if (value && *value)
    {
        result = std::string(value);
    }

    g_free(value);
    g_object_unref(settings);
    g_settings_schema_unref(schema);
    return result;
}

static std::string read_current_gtk_theme_name()
{
    auto gsettings = gsettings_string("org.gnome.desktop.interface", "gtk-theme").value_or("");
    if (!gsettings.empty())
    {
        return gsettings;
    }

    return xfconf_string("xsettings", "/Net/ThemeName", "").value_or("");
}

static std::string read_current_icon_theme_name()
{
    auto gsettings = gsettings_string("org.gnome.desktop.interface", "icon-theme").value_or("");
    if (!gsettings.empty())
    {
        return gsettings;
    }

    return xfconf_string("xsettings", "/Net/IconThemeName", "hicolor").value_or("hicolor");
}

static std::string read_current_interface_font_name()
{
    auto gsettings = gsettings_string("org.gnome.desktop.interface", "font-name").value_or("");
    if (!gsettings.empty())
    {
        return gsettings;
    }

    return xfconf_string("xsettings", "/Gtk/FontName", "Sans 11").value_or("Sans 11");
}

static std::vector<std::string> xfwm_theme_candidates_from_gtk(const std::string& gtk_theme)
{
    std::vector<std::string> candidates;
    if (gtk_theme.empty())
    {
        return candidates;
    }

    candidates.push_back(gtk_theme);
    const auto first_dash = gtk_theme.find('-');
    if (first_dash == std::string::npos)
    {
        return candidates;
    }

    const auto family = gtk_theme.substr(0, first_dash);
    const bool dark = gtk_theme.size() >= 5 &&
        gtk_theme.compare(gtk_theme.size() - 5, 5, "-dark") == 0;
    if (dark)
    {
        candidates.push_back(family + "-dark");
    }

    candidates.push_back(family);
    return candidates;
}

static std::vector<std::string> theme_roots()
{
    std::vector<std::string> roots;
    if (const char *home = g_get_home_dir())
    {
        roots.push_back(std::string(home) + "/.themes");
    }

    if (const char *data_home = g_get_user_data_dir())
    {
        roots.push_back(std::string(data_home) + "/themes");
    }

    if (auto dirs = g_get_system_data_dirs())
    {
        for (int i = 0; dirs[i]; i++)
        {
            roots.push_back(std::string(dirs[i]) + "/themes");
        }
    }

    roots.push_back("/usr/share/themes");
    roots.push_back("/usr/local/share/themes");
    return roots;
}

static std::optional<std::string> find_theme_root(const std::string& requested)
{
    if (requested.empty())
    {
        return {};
    }

    if (requested[0] == '/' && dir_exists(requested))
    {
        return requested;
    }

    for (const auto& root : theme_roots())
    {
        const auto candidate = root + "/" + requested;
        if (dir_exists(candidate))
        {
            return candidate;
        }
    }

    return {};
}

static void parse_gtk_color_scheme_line(const std::string& line, std::map<std::string, std::string>& out)
{
    auto eq = line.find("gtk-color-scheme");
    if (eq == std::string::npos)
    {
        return;
    }

    eq = line.find('=', eq);
    if (eq == std::string::npos)
    {
        return;
    }

    auto value = unquote(line.substr(eq + 1));
    std::string expanded;
    for (size_t i = 0; i < value.size(); i++)
    {
        if ((value[i] == '\\') && (i + 1 < value.size()) && (value[i + 1] == 'n'))
        {
            expanded += '\n';
            i++;
        } else
        {
            expanded += value[i];
        }
    }

    std::stringstream ss(expanded);
    std::string entry;
    while (std::getline(ss, entry))
    {
        auto colon = entry.find(':');
        if (colon == std::string::npos)
        {
            continue;
        }

        out[lower(trim(entry.substr(0, colon)))] = trim(entry.substr(colon + 1));
    }
}

static std::map<std::string, std::string> load_gtk_color_scheme(const std::string& theme_name)
{
    std::map<std::string, std::string> result;
    auto root = find_theme_root(theme_name);
    if (!root)
    {
        return result;
    }

    for (const auto& rel : {"gtk-2.0/gtkrc", "gtk-2.0/main.rc"})
    {
        std::ifstream in(*root + "/" + rel);
        std::string line;
        while (std::getline(in, line))
        {
            parse_gtk_color_scheme_line(line, result);
        }
    }

    return result;
}

static std::string read_desktop_key(const std::string& path, const std::string& key)
{
    std::ifstream in(path);
    std::string line;
    bool in_desktop = false;
    while (std::getline(in, line))
    {
        line = trim(line);
        if (line.empty() || (line[0] == '#'))
        {
            continue;
        }

        if ((line.front() == '[') && (line.back() == ']'))
        {
            in_desktop = line == "[Desktop Entry]";
            continue;
        }

        if (!in_desktop)
        {
            continue;
        }

        auto eq = line.find('=');
        if (eq == std::string::npos)
        {
            continue;
        }

        if (trim(line.substr(0, eq)) == key)
        {
            return trim(line.substr(eq + 1));
        }
    }

    return "";
}

static std::string command_basename(std::string command)
{
    command = trim(command);
    if (command.empty())
    {
        return "";
    }

    if (command.rfind("env ", 0) == 0)
    {
        command = trim(command.substr(4));
    }

    std::stringstream ss(command);
    std::string token;
    while (ss >> token)
    {
        if (token.empty())
        {
            continue;
        }

        if (token.find('=') != std::string::npos)
        {
            continue;
        }

        auto slash = token.find_last_of('/');
        return lower(slash == std::string::npos ? token : token.substr(slash + 1));
    }

    return "";
}

static std::vector<std::string> data_roots()
{
    std::vector<std::string> roots;
    if (const char *data_home = g_get_user_data_dir())
    {
        roots.push_back(data_home);
    }

    if (auto dirs = g_get_system_data_dirs())
    {
        for (int i = 0; dirs[i]; i++)
        {
            roots.push_back(dirs[i]);
        }
    }

    roots.push_back("/usr/share");
    roots.push_back("/usr/local/share");
    return roots;
}

static std::string desktop_icon_for_app(std::string app_id)
{
    if (app_id.empty())
    {
        return "";
    }

    const auto app_lower = lower(app_id);
    std::vector<std::string> direct_names = {
        app_id + ".desktop",
        app_lower + ".desktop",
    };

    for (const auto& root : data_roots())
    {
        for (const auto& name : direct_names)
        {
            const auto path = root + "/applications/" + name;
            if (file_exists(path))
            {
                auto icon = read_desktop_key(path, "Icon");
                if (!icon.empty())
                {
                    return icon;
                }
            }
        }
    }

    for (const auto& root : data_roots())
    {
        const auto appdir = root + "/applications";
        if (!dir_exists(appdir))
        {
            continue;
        }

        try
        {
            for (const auto& entry : std::filesystem::recursive_directory_iterator(appdir))
            {
                if (!entry.is_regular_file() || (entry.path().extension() != ".desktop"))
                {
                    continue;
                }

                const auto basename = lower(entry.path().stem().string());
                const auto startup = lower(read_desktop_key(entry.path().string(), "StartupWMClass"));
                const auto exec = command_basename(read_desktop_key(entry.path().string(), "Exec"));
                if ((basename == app_lower) || (startup == app_lower) || (exec == app_lower))
                {
                    auto icon = read_desktop_key(entry.path().string(), "Icon");
                    if (!icon.empty())
                    {
                        return icon;
                    }
                }
            }
        } catch (const std::exception&)
        {}
    }

    return "";
}

struct image_t;
static image_t load_icon_image(const std::string& app_id, int size);

struct image_t
{
    cairo_surface_t *surface = nullptr;
    wf::dimensions_t size = {0, 0};
    bool stretch_h = false;
    bool stretch_v = false;

    image_t() = default;
    image_t(const image_t&) = delete;
    image_t& operator =(const image_t&) = delete;

    image_t(image_t&& other) noexcept
    {
        *this = std::move(other);
    }

    image_t& operator =(image_t&& other) noexcept
    {
        if (this != &other)
        {
            reset();
            surface = other.surface;
            size = other.size;
            stretch_h = other.stretch_h;
            stretch_v = other.stretch_v;
            other.surface = nullptr;
            other.size = {0, 0};
        }

        return *this;
    }

    ~image_t()
    {
        reset();
    }

    explicit operator bool() const
    {
        return surface != nullptr;
    }

    void reset()
    {
        if (surface)
        {
            cairo_surface_destroy(surface);
            surface = nullptr;
        }
    }
};

static cairo_surface_t *surface_from_pixbuf(GdkPixbuf *pixbuf)
{
    if (!pixbuf)
    {
        return nullptr;
    }

    const int width  = gdk_pixbuf_get_width(pixbuf);
    const int height = gdk_pixbuf_get_height(pixbuf);
    const int stride = gdk_pixbuf_get_rowstride(pixbuf);
    const int channels = gdk_pixbuf_get_n_channels(pixbuf);
    const bool has_alpha = gdk_pixbuf_get_has_alpha(pixbuf);
    auto surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    auto dst = cairo_image_surface_get_data(surface);
    auto src = gdk_pixbuf_get_pixels(pixbuf);
    const int dst_stride = cairo_image_surface_get_stride(surface);

    for (int y = 0; y < height; y++)
    {
        auto d = dst + y * dst_stride;
        auto s = src + y * stride;
        for (int x = 0; x < width; x++)
        {
            const int si = x * channels;
            const uint8_t a = has_alpha ? s[si + 3] : 255;
            const uint8_t r = (s[si + 0] * a + 127) / 255;
            const uint8_t g = (s[si + 1] * a + 127) / 255;
            const uint8_t b = (s[si + 2] * a + 127) / 255;
            d[x * 4 + 0] = b;
            d[x * 4 + 1] = g;
            d[x * 4 + 2] = r;
            d[x * 4 + 3] = a;
        }
    }

    cairo_surface_mark_dirty(surface);
    return surface;
}

static image_t image_from_surface(cairo_surface_t *surface, bool stretch_h, bool stretch_v)
{
    image_t img;
    if (surface)
    {
        img.surface = surface;
        img.size = {
            cairo_image_surface_get_width(surface),
            cairo_image_surface_get_height(surface),
        };
        img.stretch_h = stretch_h;
        img.stretch_v = stretch_v;
    }

    return img;
}

static std::vector<std::string> icon_theme_roots()
{
    std::vector<std::string> roots;
    if (const char *data_home = g_get_user_data_dir())
    {
        roots.push_back(std::string(data_home) + "/icons");
    }

    if (const char *home = g_get_home_dir())
    {
        roots.push_back(std::string(home) + "/.icons");
    }

    if (auto dirs = g_get_system_data_dirs())
    {
        for (int i = 0; dirs[i]; i++)
        {
            roots.push_back(std::string(dirs[i]) + "/icons");
            roots.push_back(std::string(dirs[i]) + "/pixmaps");
        }
    }

    roots.push_back("/usr/share/icons");
    roots.push_back("/usr/share/pixmaps");
    return roots;
}

static std::optional<std::string> find_icon_file(const std::string& icon_name)
{
    if (icon_name.empty())
    {
        return {};
    }

    if ((icon_name[0] == '/') && file_exists(icon_name))
    {
        return icon_name;
    }

    const auto icon_theme = read_current_icon_theme_name();
    const std::vector<std::string> themes = {icon_theme, "hicolor", "Adwaita"};
    const std::vector<std::string> exts = {".png", ".svg", ".xpm"};

    for (const auto& root : icon_theme_roots())
    {
        if (!dir_exists(root))
        {
            continue;
        }

        for (const auto& theme : themes)
        {
            const auto theme_root = root + "/" + theme;
            if (!dir_exists(theme_root))
            {
                continue;
            }

            try
            {
                for (const auto& entry : std::filesystem::recursive_directory_iterator(theme_root))
                {
                    if (!entry.is_regular_file())
                    {
                        continue;
                    }

                    const auto stem = entry.path().stem().string();
                    const auto ext = lower(entry.path().extension().string());
                    if ((stem == icon_name) && (std::find(exts.begin(), exts.end(), ext) != exts.end()))
                    {
                        return entry.path().string();
                    }
                }
            } catch (const std::exception&)
            {}
        }

        for (const auto& ext : exts)
        {
            const auto direct = root + "/" + icon_name + ext;
            if (file_exists(direct))
            {
                return direct;
            }
        }
    }

    return {};
}

static image_t load_icon_image(const std::string& app_id, int size)
{
    const auto icon_name = desktop_icon_for_app(app_id);
    const auto icon_path = find_icon_file(icon_name.empty() ? app_id : icon_name);
    LOGD("xfce-decor: icon lookup app_id=", app_id, " icon_name=", icon_name,
        " icon_theme=", read_current_icon_theme_name(), " icon_path=", icon_path.value_or(""));
    if (!icon_path)
    {
        return {};
    }

    GError *error = nullptr;
    GdkPixbuf *pixbuf = gdk_pixbuf_new_from_file_at_scale(icon_path->c_str(), size, size, TRUE, &error);
    if (!pixbuf)
    {
        if (error)
        {
            g_error_free(error);
        }

        return {};
    }

    auto surface = surface_from_pixbuf(pixbuf);
    g_object_unref(pixbuf);
    return image_from_surface(surface, false, false);
}

static std::optional<std::string> xpm_line_string(const std::string& line)
{
    auto first = line.find('"');
    if (first == std::string::npos)
    {
        return {};
    }

    std::string result;
    bool escaped = false;
    for (size_t i = first + 1; i < line.size(); i++)
    {
        const char c = line[i];
        if (escaped)
        {
            result += c;
            escaped = false;
        } else if (c == '\\')
        {
            escaped = true;
        } else if (c == '"')
        {
            return result;
        } else
        {
            result += c;
        }
    }

    return {};
}

static cairo_surface_t *load_xpm_surface(const std::string& path,
    const std::map<std::string, wf::color_t>& colors)
{
    std::ifstream in(path);
    if (!in.good())
    {
        return nullptr;
    }

    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line))
    {
        if (auto s = xpm_line_string(line))
        {
            lines.push_back(*s);
        }
    }

    if (lines.empty())
    {
        return nullptr;
    }

    int width = 0, height = 0, ncolors = 0, cpp = 0;
    {
        std::stringstream header(lines[0]);
        header >> width >> height >> ncolors >> cpp;
    }

    if ((width <= 0) || (height <= 0) || (ncolors <= 0) || (cpp <= 0) ||
        ((int)lines.size() < 1 + ncolors + height))
    {
        return nullptr;
    }

    std::map<std::string, wf::color_t> table;
    std::set<std::string> transparent;
    for (int i = 0; i < ncolors; i++)
    {
        const auto& entry = lines[1 + i];
        if ((int)entry.size() < cpp)
        {
            continue;
        }

        const auto key = entry.substr(0, cpp);
        auto rest = trim(entry.substr(cpp));
        auto tokens = split_words(rest);
        std::optional<std::string> symbolic;
        std::optional<std::string> color;
        for (size_t j = 0; j + 1 < tokens.size(); j += 2)
        {
            if (tokens[j] == "s")
            {
                symbolic = tokens[j + 1];
            } else if (tokens[j] == "c")
            {
                color = tokens[j + 1];
            }
        }

        if (symbolic)
        {
            auto it = colors.find(lower(*symbolic));
            if (it != colors.end())
            {
                table[key] = it->second;
                continue;
            }
        }

        if (!color || (lower(*color) == "none"))
        {
            transparent.insert(key);
            continue;
        }

        if (auto parsed = parse_color(*color))
        {
            table[key] = *parsed;
        } else
        {
            table[key] = {0, 0, 0, 1};
        }
    }

    auto surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    auto data = cairo_image_surface_get_data(surface);
    const int stride = cairo_image_surface_get_stride(surface);
    std::memset(data, 0, stride * height);
    for (int y = 0; y < height; y++)
    {
        const auto& row = lines[1 + ncolors + y];
        auto d = data + y * stride;
        for (int x = 0; x < width; x++)
        {
            const int off = x * cpp;
            if ((int)row.size() < off + cpp)
            {
                continue;
            }

            const auto key = row.substr(off, cpp);
            if (transparent.count(key))
            {
                continue;
            }

            auto it = table.find(key);
            const wf::color_t color = it == table.end() ? wf::color_t{0, 0, 0, 1} : it->second;
            const uint8_t a = std::clamp<int>(std::round(color.a * 255), 0, 255);
            const uint8_t r = std::clamp<int>(std::round(color.r * a), 0, 255);
            const uint8_t g = std::clamp<int>(std::round(color.g * a), 0, 255);
            const uint8_t b = std::clamp<int>(std::round(color.b * a), 0, 255);
            d[x * 4 + 0] = b;
            d[x * 4 + 1] = g;
            d[x * 4 + 2] = r;
            d[x * 4 + 3] = a;
        }
    }

    cairo_surface_mark_dirty(surface);
    return surface;
}

static void composite_overlay(cairo_surface_t *base, const std::string& path)
{
    GError *error = nullptr;
    GdkPixbuf *pixbuf = gdk_pixbuf_new_from_file(path.c_str(), &error);
    if (!pixbuf)
    {
        if (error)
        {
            g_error_free(error);
        }

        return;
    }

    auto overlay = surface_from_pixbuf(pixbuf);
    g_object_unref(pixbuf);
    if (!overlay)
    {
        return;
    }

    auto cr = cairo_create(base);
    cairo_set_source_surface(cr, overlay, 0, 0);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(overlay);
}

static image_t load_theme_image(const std::string& theme_dir, const std::string& name,
    const std::map<std::string, wf::color_t>& colors, bool stretch_h, bool stretch_v)
{
    cairo_surface_t *surface = nullptr;
    const auto xpm = theme_dir + "/" + name + ".xpm";
    if (file_exists(xpm))
    {
        surface = load_xpm_surface(xpm, colors);
    }

    static const std::array<const char*, 5> overlay_exts = {"svg", "png", "gif", "jpg", "bmp"};
    for (auto ext : overlay_exts)
    {
        const auto path = theme_dir + "/" + name + "." + ext;
        if (!file_exists(path))
        {
            continue;
        }

        if (surface)
        {
            composite_overlay(surface, path);
        } else
        {
            GError *error = nullptr;
            GdkPixbuf *pixbuf = gdk_pixbuf_new_from_file(path.c_str(), &error);
            if (pixbuf)
            {
                surface = surface_from_pixbuf(pixbuf);
                g_object_unref(pixbuf);
            } else if (error)
            {
                g_error_free(error);
            }
        }

        break;
    }

    return image_from_surface(surface, stretch_h, stretch_v);
}

static void paint_image(cairo_t *cr, const image_t& img, wf::geometry_t geo)
{
    if (!img || (geo.width <= 0) || (geo.height <= 0))
    {
        return;
    }

    cairo_save(cr);
    cairo_rectangle(cr, geo.x, geo.y, geo.width, geo.height);
    cairo_clip(cr);
    if (img.stretch_h || img.stretch_v)
    {
        cairo_translate(cr, geo.x, geo.y);
        cairo_scale(cr, geo.width / std::max(1, img.size.width),
            geo.height / std::max(1, img.size.height));
        cairo_set_source_surface(cr, img.surface, 0, 0);
        cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_NONE);
        cairo_paint(cr);
    } else
    {
        cairo_pattern_t *pattern = cairo_pattern_create_for_surface(img.surface);
        cairo_pattern_set_extend(pattern, CAIRO_EXTEND_REPEAT);
        cairo_matrix_t matrix;
        cairo_matrix_init_translate(&matrix, -geo.x, -geo.y);
        cairo_pattern_set_matrix(pattern, &matrix);
        cairo_set_source(cr, pattern);
        cairo_paint(cr);
        cairo_pattern_destroy(pattern);
    }

    cairo_restore(cr);
}

enum button_t
{
    BUTTON_MENU,
    BUTTON_HIDE,
    BUTTON_MAXIMIZE,
    BUTTON_CLOSE,
};

enum button_state_t
{
    STATE_ACTIVE,
    STATE_INACTIVE,
    STATE_PRELIGHT,
    STATE_PRESSED,
    STATE_TOGGLED_ACTIVE,
    STATE_TOGGLED_INACTIVE,
    STATE_TOGGLED_PRELIGHT,
    STATE_TOGGLED_PRESSED,
};

static const char *button_name(button_t button, bool maximized);

struct xfwm_theme_t
{
    std::string theme_dir;
    std::map<std::string, std::string> rc;
    std::map<std::string, wf::color_t> colors;
    std::map<std::string, image_t> images;

    std::string button_layout = "O|HMC";
    std::string title_font = "Sans Bold 9";
    std::string menu_font = "Sans 11";
    std::string title_alignment = "center";
    int button_offset = 0;
    int button_spacing = 0;
    int frame_border_top = 0;
    int maximized_offset = 0;
    int title_horizontal_offset = 0;
    int title_vertical_offset_active = 0;
    int title_vertical_offset_inactive = 0;
    bool full_width_title = true;
    bool borderless_maximize = true;
    bool titleless_maximize = false;
    bool show_app_icon = true;
    int title_shadow_active = 0;
    int title_shadow_inactive = 0;

    static std::shared_ptr<xfwm_theme_t> load(const std::string& fallback_theme, bool sync_with_gtk)
    {
        auto theme = std::make_shared<xfwm_theme_t>();
        theme->load_defaults();
        theme->load_gtk_theme_colors();
        const auto configured = xfconf_string(XFWM4_CHANNEL, "/general/theme",
            fallback_theme.empty() ? DEFAULT_THEME : fallback_theme.c_str()).value_or(DEFAULT_THEME);
        const auto gtk_theme = read_current_gtk_theme_name();
        // By default honor the configured Window Manager Style theme (xfwm4
        // /general/theme). Only derive candidates from the system-wide GTK theme
        // when sync_style_with_theme is enabled.
        std::vector<std::string> candidates;
        if (sync_with_gtk)
        {
            candidates = xfwm_theme_candidates_from_gtk(gtk_theme);
        }

        candidates.push_back(configured);
        if (!fallback_theme.empty())
        {
            candidates.push_back(fallback_theme);
        }

        if (theme->output_scale_hint() > 1)
        {
            candidates.push_back(DEFAULT_HDPI_THEME);
        }

        candidates.push_back(DEFAULT_THEME);

        std::optional<std::string> dir;
        std::string theme_name;
        std::set<std::string> seen;
        for (const auto& candidate : candidates)
        {
            if (candidate.empty() || seen.count(candidate))
            {
                continue;
            }

            seen.insert(candidate);
            dir = theme->find_theme_dir(candidate);
            if (dir)
            {
                theme_name = candidate;
                break;
            }
        }

        if (dir)
        {
            theme->theme_dir = *dir;
            theme->parse_rc_file(theme->theme_dir + "/themerc");
        }

        theme->load_xfconf();
        LOGD("xfce-decor: xfwm theme configured=", configured,
            " gtk=", gtk_theme, " selected=", theme_name, " dir=", theme->theme_dir);

        theme->resolve_colors();
        theme->load_cached_values();
        theme->load_images();
        return theme;
    }

    int output_scale_hint() const
    {
        int scale = 1;
        for (auto output : wf::get_core().output_layout->get_outputs())
        {
            scale = std::max(scale, (int)std::ceil(output->handle->scale));
        }

        return scale;
    }

    void load_defaults()
    {
        const wf::color_t active_fg{1.0, 1.0, 1.0, 1.0};
        const wf::color_t inactive_fg{0.68, 0.68, 0.68, 1.0};
        const wf::color_t normal_fg{0.9, 0.9, 0.9, 1.0};
        const wf::color_t active_bg{0.16, 0.16, 0.18, 1.0};
        const wf::color_t inactive_bg{0.20, 0.20, 0.22, 1.0};
        const wf::color_t normal_bg{0.18, 0.18, 0.18, 1.0};
        const auto active_light = shade_color(active_bg, 1.3);
        const auto active_dark = shade_color(active_bg, 0.7);
        const auto active_mid = shade_color(active_bg, 1.0);
        const auto inactive_light = shade_color(inactive_bg, 1.3);
        const auto inactive_dark = shade_color(inactive_bg, 0.7);
        const auto inactive_mid = shade_color(inactive_bg, 1.0);

        rc = {
            {"theme", DEFAULT_THEME},
            {"button_layout", "O|HMC"},
            {"button_offset", "0"},
            {"button_spacing", "0"},
            {"full_width_title", "true"},
            {"title_alignment", "center"},
            {"title_font", "Sans Bold 9"},
            {"title_horizontal_offset", "0"},
            {"title_vertical_offset_active", "0"},
            {"title_vertical_offset_inactive", "0"},
            {"title_shadow_active", "false"},
            {"title_shadow_inactive", "false"},
            {"frame_border_top", "0"},
            {"maximized_offset", "0"},
            {"borderless_maximize", "true"},
            {"titleless_maximize", "false"},
            {"show_app_icon", "true"},
            {"active_text_color", color_to_hex(active_fg)},
            {"inactive_text_color", color_to_hex(inactive_fg)},
            {"active_text_shadow_color", color_to_hex(active_dark)},
            {"inactive_text_shadow_color", color_to_hex(inactive_dark)},
            {"active_border_color", color_to_hex(normal_fg)},
            {"inactive_border_color", color_to_hex(inactive_fg)},
            {"active_color_1", color_to_hex(active_bg)},
            {"active_hilight_1", color_to_hex(active_light)},
            {"active_shadow_1", color_to_hex(active_dark)},
            {"active_mid_1", color_to_hex(active_mid)},
            {"active_text_color_2", color_to_hex(normal_fg)},
            {"active_color_2", color_to_hex(normal_bg)},
            {"active_hilight_2", color_to_hex(shade_color(normal_bg, 1.3))},
            {"active_shadow_2", color_to_hex(shade_color(normal_bg, 0.7))},
            {"active_mid_2", color_to_hex(normal_bg)},
            {"inactive_color_1", color_to_hex(inactive_bg)},
            {"inactive_hilight_1", color_to_hex(inactive_light)},
            {"inactive_shadow_1", color_to_hex(inactive_dark)},
            {"inactive_mid_1", color_to_hex(inactive_mid)},
            {"inactive_text_color_2", color_to_hex(inactive_fg)},
            {"inactive_color_2", color_to_hex(normal_bg)},
            {"inactive_hilight_2", color_to_hex(shade_color(normal_bg, 1.3))},
            {"inactive_shadow_2", color_to_hex(shade_color(normal_bg, 0.7))},
            {"inactive_mid_2", color_to_hex(normal_bg)},
        };
    }

    void load_xfconf()
    {
        GError *error = nullptr;
        if (!xfconf_init(&error))
        {
            if (error)
            {
                g_error_free(error);
            }

            return;
        }

        auto channel = xfconf_channel_get(XFWM4_CHANNEL);
        if (!channel)
        {
            return;
        }

        for (auto& [key, value] : rc)
        {
            const auto property = "/general/" + key;
            gchar *str = xfconf_channel_get_string(channel, property.c_str(), nullptr);
            if (str)
            {
                value = str;
                g_free(str);
                continue;
            }

            if ((key.find("offset") != std::string::npos) || (key.find("spacing") != std::string::npos) ||
                (key == "frame_border_top") || (key == "maximized_offset"))
            {
                value = std::to_string(xfconf_channel_get_int(channel, property.c_str(), std::atoi(value.c_str())));
            } else if ((key == "full_width_title") || (key == "borderless_maximize") ||
                (key == "titleless_maximize") || (key == "show_app_icon"))
            {
                value = xfconf_channel_get_bool(channel, property.c_str(), bool_value(key, false)) ? "true" : "false";
            }
        }
    }

    void load_gtk_theme_colors()
    {
        const auto gtk_xfconf = xfconf_string("xsettings", "/Net/ThemeName", "").value_or("");
        const auto gtk_gsettings = gsettings_string("org.gnome.desktop.interface", "gtk-theme").value_or("");
        const auto gtk_theme = read_current_gtk_theme_name();
        auto scheme = load_gtk_color_scheme(gtk_theme);
        LOGD("xfce-decor: gtk theme xfconf=", gtk_xfconf, " gsettings=", gtk_gsettings,
            " selected=", gtk_theme, " colors=", scheme.size());
        auto get = [&] (const std::string& key, const std::string& fallback)
        {
            auto it = scheme.find(lower(key));
            return it == scheme.end() ? fallback : it->second;
        };

        const auto bg = get("bg_color", rc["active_color_2"]);
        const auto fg = get("fg_color", rc["active_text_color_2"]);
        const auto selected_bg = get("selected_bg_color", rc["active_color_1"]);
        const auto selected_fg = get("selected_fg_color", rc["active_text_color"]);
        const auto insensitive_bg = get("insensitive_bg_color", rc["inactive_color_1"]);
        const auto insensitive_fg = get("insensitive_fg_color", rc["inactive_text_color"]);
        LOGD("xfce-decor: palette bg=", bg, " fg=", fg, " selected_bg=", selected_bg,
            " insensitive_bg=", insensitive_bg);

        rc["active_text_color"] = selected_fg;
        rc["inactive_text_color"] = insensitive_fg;
        rc["active_border_color"] = fg;
        rc["inactive_border_color"] = insensitive_fg;
        rc["active_color_1"] = selected_bg;
        rc["active_color_2"] = bg;
        rc["active_text_color_2"] = fg;
        rc["inactive_color_1"] = insensitive_bg;
        rc["inactive_color_2"] = bg;
        rc["inactive_text_color_2"] = insensitive_fg;

        if (auto c = parse_color(selected_bg))
        {
            rc["active_hilight_1"] = color_to_hex(shade_color(*c, 1.3));
            rc["active_shadow_1"] = color_to_hex(shade_color(*c, 0.7));
            rc["active_mid_1"] = color_to_hex(*c);
        }

        if (auto c = parse_color(bg))
        {
            rc["active_hilight_2"] = color_to_hex(shade_color(*c, 1.3));
            rc["active_shadow_2"] = color_to_hex(shade_color(*c, 0.7));
            rc["active_mid_2"] = color_to_hex(*c);
            rc["inactive_hilight_2"] = color_to_hex(shade_color(*c, 1.3));
            rc["inactive_shadow_2"] = color_to_hex(shade_color(*c, 0.7));
            rc["inactive_mid_2"] = color_to_hex(*c);
        }

        if (auto c = parse_color(insensitive_bg))
        {
            rc["inactive_hilight_1"] = color_to_hex(shade_color(*c, 1.3));
            rc["inactive_shadow_1"] = color_to_hex(shade_color(*c, 0.7));
            rc["inactive_mid_1"] = color_to_hex(*c);
        }
    }

    void parse_rc_file(const std::string& path)
    {
        std::ifstream in(path);
        std::string line;
        while (std::getline(in, line))
        {
            line = trim(line);
            if (line.empty() || (line[0] == '#'))
            {
                continue;
            }

            auto eq = line.find('=');
            if (eq == std::string::npos)
            {
                continue;
            }

            rc[trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
        }
    }

    std::optional<std::string> find_theme_dir(const std::string& requested) const
    {
        if (requested.empty())
        {
            return {};
        }

        if (requested[0] == '/' && dir_exists(requested))
        {
            return requested;
        }

        std::vector<std::string> roots;
        if (const char *home = g_get_home_dir())
        {
            roots.push_back(std::string(home) + "/.themes");
        }

        if (const char *data_home = g_get_user_data_dir())
        {
            roots.push_back(std::string(data_home) + "/themes");
        }

        if (auto dirs = g_get_system_data_dirs())
        {
            for (int i = 0; dirs[i]; i++)
            {
                roots.push_back(std::string(dirs[i]) + "/themes");
            }
        }

        roots.push_back("/usr/share/themes");
        roots.push_back("/usr/local/share/themes");
        roots.push_back("/home/jgm/Development/xfce-wayland/xfwm4-git/src/xfwm4/themes");

        std::vector<std::string> names = {requested, lower(requested)};
        if (requested == DEFAULT_THEME)
        {
            names.push_back("default");
        } else if (requested == DEFAULT_HDPI_THEME)
        {
            names.push_back("default-xhdpi");
            names.push_back("default-hdpi");
        }

        for (const auto& root : roots)
        {
            for (const auto& name : names)
            {
                for (const auto& candidate : {
                    root + "/" + name + "/xfwm4",
                    root + "/" + name,
                })
                {
                    if (file_exists(candidate + "/themerc"))
                    {
                        return candidate;
                    }
                }
            }
        }

        return {};
    }

    std::string str(const std::string& key, std::string def = "") const
    {
        auto it = rc.find(key);
        return it == rc.end() ? def : it->second;
    }

    int integer(const std::string& key, int def = 0) const
    {
        auto it = rc.find(key);
        return it == rc.end() ? def : std::atoi(it->second.c_str());
    }

    bool bool_value(const std::string& key, bool def = false) const
    {
        auto it = rc.find(key);
        if (it == rc.end())
        {
            return def;
        }

        return lower(it->second) == "true";
    }

    int shadow_value(const std::string& key) const
    {
        const auto value = lower(str(key));
        if ((value == "true") || (value == "under"))
        {
            return 1;
        }

        if (value == "frame")
        {
            return 2;
        }

        return 0;
    }

    void resolve_colors()
    {
        static const std::map<std::string, wf::color_t> color_fallbacks = {
            {"active_text_color_2", {1, 1, 1, 1}},
            {"active_hilight_2", {0, 0, 0, 1}},
            {"inactive_text_color_2", {0.7, 0.7, 0.7, 1}},
            {"inactive_hilight_2", {0, 0, 0, 1}},
        };

        for (const auto& [name, color] : color_fallbacks)
        {
            colors[name] = color;
        }

        for (int pass = 0; pass < 2; pass++)
        {
            for (const auto& [key, value] : rc)
            {
                auto lkey = lower(key);
                if (auto parsed = parse_color(value))
                {
                    colors[lkey] = *parsed;
                } else
                {
                    auto it = colors.find(lower(value));
                    if (it != colors.end())
                    {
                        colors[lkey] = it->second;
                    }
                }
            }
        }
    }

    void load_cached_values()
    {
        button_layout = str("button_layout", "O|HMC");
        title_font = str("title_font", "Sans Bold 9");
        menu_font = read_current_interface_font_name();
        title_alignment = lower(str("title_alignment", "center"));
        button_offset = integer("button_offset", 0);
        button_spacing = integer("button_spacing", 0);
        frame_border_top = integer("frame_border_top", 0);
        maximized_offset = integer("maximized_offset", 0);
        title_horizontal_offset = integer("title_horizontal_offset", 0);
        title_vertical_offset_active = integer("title_vertical_offset_active", 0);
        title_vertical_offset_inactive = integer("title_vertical_offset_inactive", 0);
        full_width_title = bool_value("full_width_title", true);
        borderless_maximize = bool_value("borderless_maximize", true);
        titleless_maximize = bool_value("titleless_maximize", false);
        show_app_icon = bool_value("show_app_icon", true);
        title_shadow_active = shadow_value("title_shadow_active");
        title_shadow_inactive = shadow_value("title_shadow_inactive");
    }

    void load_pair(const std::string& name, bool stretch_h, bool stretch_v)
    {
        images[name] = load_theme_image(theme_dir, name, colors, stretch_h, stretch_v);
    }

    void load_images()
    {
        static const std::array<const char*, 8> pieces = {
            "left", "right", "bottom", "bottom-left", "bottom-right", "top-left", "top-right", "title",
        };
        for (auto piece : pieces)
        {
            for (auto state : {"active", "inactive"})
            {
                load_pair(std::string(piece) + "-" + state, false, false);
                load_pair(std::string(piece) + "-" + state + "-stretch",
                    (std::string(piece) != "left") && (std::string(piece) != "right"),
                    (std::string(piece) == "left") || (std::string(piece) == "right"));
            }
        }

        for (int i = 1; i <= 5; i++)
        {
            for (auto state : {"active", "inactive"})
            {
                load_pair("title-" + std::to_string(i) + "-" + state, false, false);
                load_pair("top-" + std::to_string(i) + "-" + state, false, false);
            }
        }

        for (auto button : {"menu", "hide", "maximize", "maximize-toggled", "close"})
        {
            for (auto state : {"active", "inactive", "prelight", "pressed"})
            {
                load_pair(std::string(button) + "-" + state, false, false);
            }
        }
    }

    const image_t& img(const std::string& name) const
    {
        static image_t empty;
        auto it = images.find(name);
        return it == images.end() ? empty : it->second;
    }

    const image_t& active_img(const std::string& name, bool active) const
    {
        const auto state = active ? "active" : "inactive";
        const auto& stretch = img(name + "-" + state + "-stretch");
        if (stretch)
        {
            return stretch;
        }

        return img(name + "-" + state);
    }

    wf::color_t color(const std::string& name, wf::color_t def) const
    {
        auto it = colors.find(lower(name));
        return it == colors.end() ? def : it->second;
    }

    int left_width(bool active) const
    {
        return active_img("left", active).size.width;
    }

    int right_width(bool active) const
    {
        return active_img("right", active).size.width;
    }

    int bottom_height(bool active) const
    {
        return active_img("bottom", active).size.height;
    }

    wf::dimensions_t image_size(const std::string& name, bool active) const
    {
        return active_img(name, active).size;
    }

    int top_height(bool active) const
    {
        auto& title = active_img("title", active);
        if (title)
        {
            return title.size.height;
        }

        return img(std::string("title-3-") + (active ? "active" : "inactive")).size.height;
    }

    const image_t& button_img(button_t button, bool maximized, const std::string& state) const
    {
        if (button == BUTTON_MAXIMIZE && maximized)
        {
            const auto& toggled = img("maximize-toggled-" + state);
            if (toggled)
            {
                return toggled;
            }
        }

        return img(std::string(button_name(button, false)) + "-" + state);
    }
};

static const char *button_name(button_t button, bool maximized)
{
    switch (button)
    {
      case BUTTON_MENU:
        return "menu";
      case BUTTON_HIDE:
        return "hide";
      case BUTTON_MAXIMIZE:
        return maximized ? "maximize-toggled" : "maximize";
      case BUTTON_CLOSE:
      default:
        return "close";
    }
}

static std::optional<button_t> button_from_char(char c)
{
    switch (c)
    {
      case 'O':
        return BUTTON_MENU;
      case 'H':
        return BUTTON_HIDE;
      case 'M':
        return BUTTON_MAXIMIZE;
      case 'C':
        return BUTTON_CLOSE;
      default:
        return {};
    }
}

struct placed_button_t
{
    button_t button;
    wf::geometry_t geometry;
};

enum class menu_action_t
{
    NONE,
    TOGGLE_MAXIMIZE,
    MINIMIZE,
    MOVE,
    RESIZE,
    TOGGLE_ABOVE,
    SEND_TO_BACK,
    TOGGLE_FULLSCREEN,
    TOGGLE_STICKY,
    MOVE_TO_WORKSPACE,
    CLOSE,
};

struct menu_item_t
{
    std::string label;
    menu_action_t action = menu_action_t::NONE;
    bool separator = false;
    bool checked = false;
    bool enabled = true;
    std::optional<wf::point_t> workspace;
};

class xfce_context_menu_node_t : public wf::scene::node_t
{
    std::shared_ptr<xfwm_theme_t> theme;
    wf::pointf_t origin;
    wf::dimensions_t size = {1, 1};
    wf::owned_texture_t texture;
    std::vector<wf::geometry_t> rows;

  public:
    std::vector<menu_item_t> items;
    int hovered = -1;

    xfce_context_menu_node_t(std::shared_ptr<xfwm_theme_t> theme,
        wf::pointf_t origin, std::vector<menu_item_t> items) :
        node_t(false), theme(theme), origin(origin), items(std::move(items))
    {
        rebuild();
    }

    wf::geometry_t get_bounding_box() override
    {
        return wf::geometry_t{origin.x, origin.y, (double)size.width, (double)size.height};
    }

    std::optional<wf::scene::input_node_t> find_node_at(const wf::pointf_t&) override
    {
        return {};
    }

    int item_at(wf::pointf_t global) const
    {
        const wf::pointf_t local = global - origin;
        for (size_t i = 0; i < rows.size(); i++)
        {
            if (!items[i].separator && items[i].enabled && (rows[i] & local))
            {
                return i;
            }
        }

        return -1;
    }

    void set_hovered(int next)
    {
        if (hovered != next)
        {
            hovered = next;
            rebuild();
        }
    }

    void clamp_to_output(wf::output_t *output)
    {
        if (!output)
        {
            return;
        }

        auto geo = output->get_layout_geometry();
        origin.x = std::clamp(origin.x, (double)geo.x,
            (double)geo.x + std::max(0.0, (double)geo.width - size.width));
        origin.y = std::clamp(origin.y, (double)geo.y,
            (double)geo.y + std::max(0.0, (double)geo.height - size.height));
        rebuild();
    }

    class render_instance_t : public wf::scene::render_instance_t
    {
        std::shared_ptr<xfce_context_menu_node_t> self;
        wf::scene::damage_callback push_damage;
        wf::signal::connection_t<wf::scene::node_damage_signal> on_damage =
            [=] (wf::scene::node_damage_signal *data)
        {
            push_damage(data->region);
        };

      public:
        render_instance_t(xfce_context_menu_node_t *self, wf::scene::damage_callback push_damage)
        {
            this->self = std::dynamic_pointer_cast<xfce_context_menu_node_t>(self->shared_from_this());
            this->push_damage = push_damage;
            self->connect(&on_damage);
        }

        void schedule_instructions(std::vector<wf::scene::render_instruction_t>& instructions,
            const wf::render_target_t& target, wf::regionf_t& damage) override
        {
            auto region = self->get_bounding_box();
            auto our_damage = damage & region;
            if (!our_damage.empty())
            {
                instructions.push_back({.instance = this, .target = target, .damage = std::move(our_damage)});
            }
        }

        void render(const wf::scene::render_instruction_t& data) override
        {
            if (self->texture.get_texture())
            {
                data.pass->add_texture(self->texture.get_texture(), data.target,
                    self->get_bounding_box(), data.damage);
            }
        }
    };

    void gen_render_instances(std::vector<wf::scene::render_instance_uptr>& instances,
        wf::scene::damage_callback push_damage, wf::output_t*) override
    {
        instances.push_back(std::make_unique<render_instance_t>(this, push_damage));
    }

    void rebuild()
    {
        constexpr int row_height = 34;
        constexpr int separator_height = 9;
        constexpr int horizontal_padding = 28;
        constexpr int vertical_padding = 8;
        constexpr int min_width = 290;

        rows.clear();
        int width = min_width;
        int y = vertical_padding;

        auto measure_surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
        auto measure_cr = cairo_create(measure_surface);
        PangoLayout *layout = pango_cairo_create_layout(measure_cr);
        PangoFontDescription *font = pango_font_description_from_string(
            theme ? theme->menu_font.c_str() : "Sans 11");
        pango_layout_set_font_description(layout, font);
        for (const auto& item : items)
        {
            if (item.separator)
            {
                rows.push_back({0, (double)y, (double)min_width, (double)separator_height});
                y += separator_height;
                continue;
            }

            int text_w = 0, text_h = 0;
            pango_layout_set_text(layout, item.label.c_str(), -1);
            pango_layout_get_pixel_size(layout, &text_w, &text_h);
            width = std::max(width, text_w + horizontal_padding * 2 + 22);
            rows.push_back({0, (double)y, (double)min_width, (double)row_height});
            y += row_height;
        }

        pango_font_description_free(font);
        g_object_unref(layout);
        cairo_destroy(measure_cr);
        cairo_surface_destroy(measure_surface);

        size = {width, std::max(1, y + vertical_padding)};
        for (auto& row : rows)
        {
            row.width = width;
        }

        auto surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size.width, size.height);
        auto cr = cairo_create(surface);
        cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
        cairo_paint(cr);
        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

        const auto bg = theme ? theme->color("active_hilight_2", {0.12, 0.12, 0.12, 1}) :
            wf::color_t{0.12, 0.12, 0.12, 1};
        const auto border = theme ? theme->color("active_shadow_2", {0.35, 0.35, 0.35, 1}) :
            wf::color_t{0.35, 0.35, 0.35, 1};
        const auto text = theme ? theme->color("active_text_color_2", {0.92, 0.92, 0.92, 1}) :
            wf::color_t{0.92, 0.92, 0.92, 1};
        const auto disabled = theme ? theme->color("inactive_text_color_2", {0.55, 0.55, 0.55, 1}) :
            wf::color_t{0.55, 0.55, 0.55, 1};
        const auto selected = theme ? theme->color("active_hilight_1", shade_color(bg, 1.35)) :
            shade_color(bg, 1.35);
        const auto selected_text = theme ? theme->color("active_text_color", text) : text;

        set_cairo_color(cr, bg);
        cairo_rectangle(cr, 0.5, 0.5, size.width - 1, size.height - 1);
        cairo_fill(cr);
        set_cairo_color(cr, border);
        cairo_rectangle(cr, 0.5, 0.5, size.width - 1, size.height - 1);
        cairo_stroke(cr);

        PangoLayout *text_layout = pango_cairo_create_layout(cr);
        PangoFontDescription *text_font = pango_font_description_from_string(
            theme ? theme->menu_font.c_str() : "Sans 11");
        pango_layout_set_font_description(text_layout, text_font);
        pango_layout_set_auto_dir(text_layout, false);

        for (size_t i = 0; i < items.size(); i++)
        {
            const auto& item = items[i];
            const auto& row = rows[i];
            if (item.separator)
            {
                set_cairo_color(cr, border);
                cairo_rectangle(cr, 8, std::floor(row.y + row.height / 2.0), size.width - 16, 1);
                cairo_fill(cr);
                continue;
            }

            const bool selected_row = item.enabled && ((int)i == hovered);
            if (selected_row)
            {
                set_cairo_color(cr, selected);
                cairo_rectangle(cr, 1, row.y, size.width - 2, row.height);
                cairo_fill(cr);
            }

            if (item.checked)
            {
                set_cairo_color(cr, selected_row ? selected_text : text);
                cairo_arc(cr, 15, row.y + row.height / 2.0, 2.2, 0, 2 * M_PI);
                cairo_fill(cr);
            }

            pango_layout_set_text(text_layout, item.label.c_str(), -1);
            int text_w = 0, text_h = 0;
            pango_layout_get_pixel_size(text_layout, &text_w, &text_h);
            set_cairo_color(cr, item.enabled ? (selected_row ? selected_text : text) : disabled);
            cairo_move_to(cr, horizontal_padding, row.y + std::floor((row.height - text_h) / 2.0));
            pango_cairo_show_layout(cr, text_layout);
        }

        pango_font_description_free(text_font);
        g_object_unref(text_layout);
        cairo_destroy(cr);
        texture = wf::owned_texture_t{surface};
        cairo_surface_destroy(surface);
        if (parent())
        {
            wf::scene::damage_node(shared_from_this(), get_bounding_box());
        }
    }
};

class xfce_decoration_node_t : public wf::scene::node_t, public wf::pointer_interaction_t,
    public wf::touch_interaction_t, public wf::keyboard_interaction_t
{
    std::weak_ptr<wf::toplevel_view_interface_t> view;
    std::shared_ptr<xfwm_theme_t> theme;
    wf::owned_texture_t texture;
    image_t app_icon;
    std::string cached_app_id;
    wf::dimensions_t content_size = {1, 1};
    wf::dimensions_t frame_size = {1, 1};
    wf::pointf_t offset = {0, 0};
    wf::regionf_t input_region;
    std::vector<placed_button_t> buttons;
    std::optional<button_t> hovered;
    std::optional<button_t> pressed;
    std::optional<wf::pointf_t> current_input;
    bool grabbed = false;
    wf::pointf_t grab_origin = {0, 0};
    wf::wl_timer<false> double_click_timer;
    bool double_click_at_release = false;
    std::string cached_title;
    bool cached_active = false;
    bool cached_maximized = false;
    std::shared_ptr<xfce_context_menu_node_t> menu;
    std::unique_ptr<wf::input_grab_t> menu_grab;

    wf::signal::connection_t<wf::view_title_changed_signal> title_set =
        [=] (wf::view_title_changed_signal*)
    {
        rebuild();
    };

    wf::signal::connection_t<wf::view_app_id_changed_signal> app_id_set =
        [=] (wf::view_app_id_changed_signal*)
    {
        reload_app_icon();
        rebuild();
    };

  public:
    xfce_decoration_node_t(wayfire_toplevel_view view, std::shared_ptr<xfwm_theme_t> theme) :
        node_t(false), view(view->weak_from_this()), theme(theme)
    {
        view->connect(&title_set);
        view->connect(&app_id_set);
    }

    ~xfce_decoration_node_t()
    {
        close_context_menu();
    }

    wf::pointf_t get_offset() const
    {
        return offset;
    }

    wf::geometry_t get_bounding_box() override
    {
        return wf::construct_box(offset, frame_size);
    }

    int left_margin() const
    {
        return std::max(0, -(int)offset.x);
    }

    int top_margin() const
    {
        return std::max(0, -(int)offset.y);
    }

    int right_margin() const
    {
        return std::max(0, frame_size.width - content_size.width - left_margin());
    }

    int bottom_margin() const
    {
        return std::max(0, frame_size.height - content_size.height - top_margin());
    }

    bool is_maximized() const
    {
        if (auto v = view.lock())
        {
            return v->pending_tiled_edges() == wf::TILED_EDGES_ALL;
        }

        return false;
    }

    bool is_fullscreen() const
    {
        if (auto v = view.lock())
        {
            return v->toplevel()->current().fullscreen;
        }

        return false;
    }

    void set_theme(std::shared_ptr<xfwm_theme_t> next)
    {
        close_context_menu();
        theme = next;
        reload_app_icon();
        rebuild();
    }

    void reload_app_icon()
    {
        app_icon = {};
        cached_app_id.clear();
        auto v = view.lock();
        if (!v || !theme || !theme->show_app_icon)
        {
            return;
        }

        cached_app_id = v->get_app_id();
        const auto& menu = theme->img("menu-active");
        const int visible_title = visible_titlebar_height(v->activated, is_maximized());
        if (visible_title <= 0)
        {
            return;
        }

        const int max_visible_icon = std::max(1, visible_title - 12);
        const int icon_size = std::max(1,
            std::min({menu.size.width, menu.size.height, max_visible_icon}));
        app_icon = load_icon_image(cached_app_id, icon_size);
    }

    wf::decoration_margins_t margins_for(const wf::toplevel_state_t& state) const
    {
        if (state.fullscreen || !theme)
        {
            return {0, 0, 0, 0};
        }

        const bool active = true;
        const bool maximized = state.tiled_edges == wf::TILED_EDGES_ALL;
        const int top = visible_titlebar_height(active, maximized);
        if (maximized && theme->borderless_maximize)
        {
            return {0, 0, 0, (double)top};
        }

        return {
            .left = (double)theme->left_width(active),
            .right = (double)theme->right_width(active),
            .bottom = (double)theme->bottom_height(active),
            .top = (double)top,
        };
    }

    int top_clip_for(bool active, bool maximized) const
    {
        // Mirrors xfwm4 frameBorderTop() (frame.c) and xfwl frame_metrics():
        // frame_border_top is only clipped from the titlebar when the window is
        // maximized with borderless_maximize. Normal (and non-borderless) windows
        // show the full title pixmap, so the clip is 0.
        if (!maximized || !theme->borderless_maximize)
        {
            return 0;
        }

        if (theme->titleless_maximize)
        {
            return theme->top_height(active);
        }

        // No installed xfwm4 theme ships a separate top-* strip; xfwm4/xfwl would
        // clip that strip's height here when present, falling back to frame_border_top.
        return theme->frame_border_top;
    }

    int visible_titlebar_height(bool active, bool maximized) const
    {
        if (!theme)
        {
            return 1;
        }

        return std::max(0, theme->top_height(active) - top_clip_for(active, maximized));
    }

    void resize(wf::dimensions_t dims)
    {
        frame_size = dims;
        rebuild();
    }

    void rebuild()
    {
        auto v = view.lock();
        if (!v || !theme || is_fullscreen())
        {
            content_size = frame_size;
            offset = {0, 0};
            input_region.clear();
            texture = {};
            return;
        }

        const bool active = v->activated;
        const bool maximized = is_maximized();
        cached_active = active;
        cached_maximized = maximized;
        cached_title = v->get_title();
        if (cached_app_id != v->get_app_id())
        {
            reload_app_icon();
        }

        int left = theme->left_width(active);
        int right = theme->right_width(active);
        const int top_clip = top_clip_for(active, maximized);
        int top = visible_titlebar_height(active, maximized);
        int bottom = theme->bottom_height(active);
        if (maximized && theme->borderless_maximize)
        {
            left = right = bottom = 0;
        }

        content_size = {
            std::max(1, frame_size.width - left - right),
            std::max(1, frame_size.height - top - bottom),
        };
        offset = {-(double)left, -(double)top};
        if ((frame_size.width <= 0) || (frame_size.height <= 0))
        {
            texture = {};
            return;
        }

        auto surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, frame_size.width, frame_size.height);
        auto cr = cairo_create(surface);
        cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
        cairo_paint(cr);
        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
        buttons.clear();
        render_frame(cr, active, maximized, left, right, top, bottom, top_clip);
        cairo_destroy(cr);
        texture = wf::owned_texture_t{surface};
        cairo_surface_destroy(surface);

        input_region.clear();
        if (top > 0)
        {
            input_region |= wf::geometry_t{0, 0, (double)frame_size.width, (double)top};
        }

        input_region |= wf::geometry_t{0, (double)top, (double)left, (double)content_size.height};
        input_region |= wf::geometry_t{(double)(left + content_size.width), (double)top,
            (double)right, (double)content_size.height};
        input_region |= wf::geometry_t{0, (double)(top + content_size.height),
            (double)frame_size.width, (double)bottom};

        wf::scene::damage_node(shared_from_this(), get_bounding_box());
    }

    void render_frame(cairo_t *cr, bool active, bool maximized, int left, int right, int top, int bottom,
        int top_clip)
    {
        const int w = frame_size.width;
        const int h = frame_size.height;
        const auto state = std::string(active ? "active" : "inactive");
        const auto tl = theme->image_size("top-left", active);
        const auto tr = theme->image_size("top-right", active);
        const auto bl = theme->image_size("bottom-left", active);
        const auto br = theme->image_size("bottom-right", active);
        const int title_left = maximized && theme->borderless_maximize ? left : tl.width;
        const int title_right = maximized && theme->borderless_maximize ? right : tr.width;
        const int bottom_left = maximized && theme->borderless_maximize ? left : bl.width;
        const int bottom_right = maximized && theme->borderless_maximize ? right : br.width;

        if (!(maximized && theme->borderless_maximize))
        {
            paint_image(cr, theme->active_img("top-left", active), {0, 0, (double)tl.width, (double)tl.height});
            paint_image(cr, theme->active_img("top-right", active), {(double)(w - tr.width), 0,
                (double)tr.width, (double)tr.height});
        }

        paint_titlebar(cr, active, maximized, title_left, title_right, top, top_clip);
        if (maximized && theme->borderless_maximize)
        {
            return;
        }

        const int left_h = std::max(0, h - top - bl.height);
        const int right_h = std::max(0, h - top - br.height);
        paint_image(cr, theme->active_img("left", active), {0, (double)top, (double)left, (double)left_h});
        paint_image(cr, theme->active_img("right", active),
            {(double)(w - right), (double)top, (double)right, (double)right_h});
        paint_image(cr, theme->active_img("bottom-left", active), {0, (double)(h - bl.height),
            (double)bl.width, (double)bl.height});
        paint_image(cr, theme->active_img("bottom", active),
            {(double)bottom_left, (double)(h - bottom),
                (double)std::max(0, w - bottom_left - bottom_right), (double)bottom});
        paint_image(cr, theme->active_img("bottom-right", active),
            {(double)(w - br.width), (double)(h - br.height), (double)br.width, (double)br.height});
    }

    void paint_titlebar(cairo_t *cr, bool active, bool maximized, int left, int right, int top, int top_clip)
    {
        const int title_w = std::max(0, frame_size.width - left - right);
        if ((title_w <= 0) || (top <= 0))
        {
            return;
        }

        const auto state = std::string(active ? "active" : "inactive");
        auto button_bounds = layout_buttons(active, maximized, left, right, top);
        const int deco_top = theme->top_height(active);
        const int y_offset = -top_clip;
        const auto& stretched = theme->img("title-" + state + "-stretch");
        if (stretched)
        {
            paint_image(cr, stretched, {(double)left, (double)y_offset, (double)title_w, (double)deco_top});
        } else
        {
            int rel_left = std::clamp(button_bounds.first, left, frame_size.width - right) - left;
            int rel_right = std::clamp(button_bounds.second, left, frame_size.width - right) - left;
            if (rel_left > rel_right)
            {
                std::swap(rel_left, rel_right);
            }

            int x = left;
            const int w2 = theme->img("title-2-" + state).size.width;
            const int w4 = theme->img("title-4-" + state).size.width;
            int w1 = rel_left;
            int w5 = title_w - rel_right;
            if (!theme->full_width_title)
            {
                w1 = std::max(0, title_w / 5);
                w5 = w1;
            }

            const int w3 = std::max(0, title_w - w1 - w2 - w4 - w5);
            paint_image(cr, theme->img("title-1-" + state), {(double)x, (double)y_offset, (double)w1, (double)deco_top});
            x += w1;
            paint_image(cr, theme->img("title-2-" + state), {(double)x, (double)y_offset, (double)w2, (double)deco_top});
            x += w2;
            paint_image(cr, theme->img("title-3-" + state), {(double)x, (double)y_offset, (double)w3, (double)deco_top});
            x += w3;
            paint_image(cr, theme->img("title-4-" + state), {(double)x, (double)y_offset, (double)w4, (double)deco_top});
            x += w4;
            paint_image(cr, theme->img("title-5-" + state), {(double)x, (double)y_offset, (double)w5, (double)deco_top});
        }

        paint_title_text(cr, active, left, right, top, button_bounds.first, button_bounds.second);
        for (const auto& btn : buttons)
        {
            auto state_name = state;
            if (pressed && (*pressed == btn.button))
            {
                state_name = "pressed";
            } else if (hovered && (*hovered == btn.button))
            {
                state_name = "prelight";
            }

            // Some themes omit prelight/pressed button pixmaps; fall back to the
            // base active/inactive pixmap so the button does not disappear on
            // hover or press.
            const image_t* img = &theme->button_img(btn.button, maximized, state_name);
            if (!*img && (state_name != state))
            {
                img = &theme->button_img(btn.button, maximized, state);
            }

            if (*img)
            {
                paint_image(cr, *img, btn.geometry);
                if ((btn.button == BUTTON_MENU) && app_icon)
                {
                    const double icon_w = app_icon.size.width;
                    const double icon_h = app_icon.size.height;
                    paint_image(cr, app_icon, {
                        btn.geometry.x + std::floor((btn.geometry.width - icon_w) / 2.0),
                        btn.geometry.y + std::floor((btn.geometry.height - icon_h) / 2.0),
                        icon_w,
                        icon_h,
                    });
                }
            }
        }
    }

    std::pair<int, int> layout_buttons(bool active, bool maximized, int left, int right, int top)
    {
        const int spacing = theme->button_spacing;
        const int offset = maximized && theme->borderless_maximize ? theme->maximized_offset : theme->button_offset;
        const int deco_top = theme->top_height(active);
        const int y_offset = top - deco_top;
        int x = std::max(0, left + offset);
        int right_edge = frame_size.width - right - offset;
        const auto state = std::string(active ? "active" : "inactive");
        size_t sep = theme->button_layout.find('|');
        const std::string start = sep == std::string::npos ? theme->button_layout : theme->button_layout.substr(0, sep);
        const std::string end = sep == std::string::npos ? "" : theme->button_layout.substr(sep + 1);

        for (char c : start)
        {
            auto btn = button_from_char(c);
            if (!btn)
            {
                continue;
            }

            const auto& img = theme->button_img(*btn, maximized, state);
            if (!img)
            {
                continue;
            }

            if (x + img.size.width + spacing < right_edge)
            {
                // Integer centering keeps buttons on whole pixels like xfwm4.
                wf::geometry_t geo{(double)x, (double)(y_offset + ((deco_top - img.size.height + 1) / 2)), // NOLINT(bugprone-integer-division)
                    (double)img.size.width, (double)img.size.height};
                buttons.push_back({*btn, geo});
                x += img.size.width + spacing;
            }
        }

        int left_bound = x + spacing;
        x = frame_size.width - right + spacing - offset;
        for (auto it = end.rbegin(); it != end.rend(); ++it)
        {
            auto btn = button_from_char(*it);
            if (!btn)
            {
                continue;
            }

            const auto& img = theme->button_img(*btn, maximized, state);
            if (!img)
            {
                continue;
            }

            if (x - img.size.width - spacing > left_bound)
            {
                x -= img.size.width + spacing;
                // Integer centering keeps buttons on whole pixels like xfwm4.
                wf::geometry_t geo{(double)x, (double)(y_offset + ((deco_top - img.size.height + 1) / 2)), // NOLINT(bugprone-integer-division)
                    (double)img.size.width, (double)img.size.height};
                buttons.push_back({*btn, geo});
            }
        }

        return {left_bound - 2 * spacing, x};
    }

    void paint_title_text(cairo_t *cr, bool active, int left, int right, int top, int btn_left, int btn_right)
    {
        auto v = view.lock();
        if (!v)
        {
            return;
        }

        PangoLayout *layout = pango_cairo_create_layout(cr);
        PangoFontDescription *font = pango_font_description_from_string(theme->title_font.c_str());
        pango_layout_set_font_description(layout, font);
        pango_layout_set_auto_dir(layout, false);
        pango_layout_set_text(layout, v->get_title().c_str(), -1);
        int text_w = 0, text_h = 0;
        pango_layout_get_pixel_size(layout, &text_w, &text_h);

        const int voffset = active ? theme->title_vertical_offset_active : theme->title_vertical_offset_inactive;
        const int deco_top = theme->top_height(active);
        const int y_offset = top - deco_top;
        int y = y_offset + voffset + (deco_top - text_h) / 2;
        if (y + text_h > top)
        {
            y = std::max(0, top - text_h);
        }

        int area_left = std::max(left, btn_left);
        int area_right = std::min(frame_size.width - right, btn_right);
        if (area_right <= area_left)
        {
            area_left = left;
            area_right = frame_size.width - right;
        }

        int x = area_left + theme->title_horizontal_offset;
        if (theme->title_alignment == "right")
        {
            x = area_right - text_w - theme->title_horizontal_offset;
        } else if (theme->title_alignment == "center")
        {
            x = area_left + (area_right - area_left - text_w) / 2;
        }

        x = std::max(area_left + theme->title_horizontal_offset, x);

        cairo_save(cr);
        cairo_rectangle(cr, area_left, 0, std::max(0, area_right - area_left), top);
        cairo_clip(cr);
        cairo_translate(cr, x, y);

        const int shadow = active ? theme->title_shadow_active : theme->title_shadow_inactive;
        if (shadow)
        {
            set_cairo_color(cr, theme->color(active ? "active_text_shadow_color" : "inactive_text_shadow_color", {0, 0, 0, 1}));
            if (shadow == 1)
            {
                cairo_translate(cr, 1, 1);
                pango_cairo_show_layout(cr, layout);
                cairo_translate(cr, -1, -1);
            } else
            {
                cairo_translate(cr, -1, 0);
                pango_cairo_show_layout(cr, layout);
                cairo_translate(cr, 1, -1);
                pango_cairo_show_layout(cr, layout);
                cairo_translate(cr, 1, 1);
                pango_cairo_show_layout(cr, layout);
                cairo_translate(cr, -1, 1);
                pango_cairo_show_layout(cr, layout);
                cairo_translate(cr, 0, -1);
            }
        }

        set_cairo_color(cr, theme->color(active ? "active_text_color" : "inactive_text_color", {1, 1, 1, 1}));
        pango_cairo_show_layout(cr, layout);
        cairo_restore(cr);
        pango_font_description_free(font);
        g_object_unref(layout);
    }

    std::optional<wf::scene::input_node_t> find_node_at(const wf::pointf_t& at) override
    {
        auto v = view.lock();
        if (!v || !v->is_mapped())
        {
            return {};
        }

        wf::pointf_t local = at - offset;
        if (input_region.contains_pointf(local))
        {
            return wf::scene::input_node_t{.node = this, .local_coords = local};
        }

        return {};
    }

    pointer_interaction_t& pointer_interaction() override
    {
        return *this;
    }

    touch_interaction_t& touch_interaction() override
    {
        return *this;
    }

    class render_instance_t : public wf::scene::render_instance_t
    {
        std::shared_ptr<xfce_decoration_node_t> self;
        wf::scene::damage_callback push_damage;
        wf::signal::connection_t<wf::scene::node_damage_signal> on_damage =
            [=] (wf::scene::node_damage_signal *data)
        {
            push_damage(data->region);
        };

      public:
        render_instance_t(xfce_decoration_node_t *self, wf::scene::damage_callback push_damage)
        {
            this->self = std::dynamic_pointer_cast<xfce_decoration_node_t>(self->shared_from_this());
            this->push_damage = push_damage;
            self->connect(&on_damage);
        }

        void schedule_instructions(std::vector<wf::scene::render_instruction_t>& instructions,
            const wf::render_target_t& target, wf::regionf_t& damage) override
        {
            auto region = self->get_bounding_box();
            auto our_damage = damage & region;
            if (!our_damage.empty())
            {
                instructions.push_back({.instance = this, .target = target, .damage = std::move(our_damage)});
            }
        }

        void render(const wf::scene::render_instruction_t& data) override
        {
            if (self->texture.get_texture())
            {
                data.pass->add_texture(self->texture.get_texture(), data.target,
                    self->get_bounding_box(), data.damage);
            }
        }
    };

    void gen_render_instances(std::vector<wf::scene::render_instance_uptr>& instances,
        wf::scene::damage_callback push_damage, wf::output_t*) override
    {
        instances.push_back(std::make_unique<render_instance_t>(this, push_damage));
    }

    void update_hover(std::optional<button_t> next)
    {
        if (hovered != next)
        {
            hovered = next;
            rebuild();
        }
    }

    std::optional<button_t> button_at(wf::pointf_t point)
    {
        for (const auto& btn : buttons)
        {
            if (btn.geometry & point)
            {
                return btn.button;
            }
        }

        return {};
    }

    uint32_t resize_edges(wf::pointf_t point) const
    {
        uint32_t edges = 0;
        const int side_grip = std::max(MIN_RESIZE_HANDLE, std::max(left_margin(), right_margin()));
        const int bottom_grip = std::max(MIN_RESIZE_HANDLE, bottom_margin());
        const int top_grip = std::max(MIN_RESIZE_HANDLE, theme ? theme->frame_border_top : 0);
        if (point.x < side_grip)
        {
            edges |= WLR_EDGE_LEFT;
        } else if (point.x >= frame_size.width - side_grip)
        {
            edges |= WLR_EDGE_RIGHT;
        }

        if (point.y < top_grip)
        {
            edges |= WLR_EDGE_TOP;
        } else if (point.y >= frame_size.height - bottom_grip)
        {
            edges |= WLR_EDGE_BOTTOM;
        }

        return edges;
    }

    bool titlebar_at(wf::pointf_t point) const
    {
        return (point.y >= 0) && (point.y < top_margin());
    }

    void update_cursor()
    {
        if (menu)
        {
            wf::get_core().set_cursor("default");
            return;
        }

        uint32_t edges = current_input ? resize_edges(*current_input) : 0;
        wf::get_core().set_cursor(edges ? wlr_xcursor_get_resize_name((wlr_edges)edges) : "default");
    }

    std::vector<menu_item_t> build_context_menu_items()
    {
        std::vector<menu_item_t> result;
        auto v = view.lock();
        if (!v)
        {
            return result;
        }

        const bool maximized = v->pending_tiled_edges() == wf::TILED_EDGES_ALL;
        const bool fullscreen = v->pending_fullscreen();
        const bool above = v->has_data("wm-actions-above");

        result.push_back({maximized ? "Unmaximize" : "Maximize", menu_action_t::TOGGLE_MAXIMIZE});
        result.push_back({"Minimize", menu_action_t::MINIMIZE});
        result.push_back({"Move", menu_action_t::MOVE});
        result.push_back({"Resize", menu_action_t::RESIZE});
        result.push_back({.separator = true});
        result.push_back({above ? "Same as Other Windows" : "Always on Top", menu_action_t::TOGGLE_ABOVE,
            false, above});
        result.push_back({"Send to Back", menu_action_t::SEND_TO_BACK});
        result.push_back({.separator = true});
        result.push_back({fullscreen ? "Unfullscreen" : "Fullscreen", menu_action_t::TOGGLE_FULLSCREEN,
            false, fullscreen});
        result.push_back({"Always on Visible Workspace", menu_action_t::TOGGLE_STICKY, false, v->sticky});

        if (auto wset = v->get_wset())
        {
            const auto grid = wset->get_workspace_grid_size();
            const auto current = wset->get_view_main_workspace(v);
            if ((grid.width * grid.height) > 1)
            {
                result.push_back({.separator = true});
                for (int y = 0; y < grid.height; y++)
                {
                    for (int x = 0; x < grid.width; x++)
                    {
                        wf::point_t ws{x, y};
                        if (!wset->is_workspace_valid(ws))
                        {
                            continue;
                        }

                        const int number = y * grid.width + x + 1;
                        menu_item_t item;
                        item.label = "Move to Workspace " + std::to_string(number);
                        item.action = menu_action_t::MOVE_TO_WORKSPACE;
                        item.checked = (ws == current);
                        item.workspace = ws;
                        result.push_back(item);
                    }
                }
            }
        }

        result.push_back({.separator = true});
        result.push_back({"Close", menu_action_t::CLOSE});
        return result;
    }

    void open_context_menu()
    {
        auto v = view.lock();
        if (!v || !v->get_output() || menu)
        {
            return;
        }

        menu = std::make_shared<xfce_context_menu_node_t>(theme,
            wf::get_core().get_cursor_position(), build_context_menu_items());
        menu->clamp_to_output(v->get_output());
        wf::scene::add_front(wf::get_core().scene()->layers[(int)wf::scene::layer::OVERLAY], menu);
        menu_grab = std::make_unique<wf::input_grab_t>("xfce-decor-menu",
            v->get_output(), this, this, this);
        menu_grab->grab_input(wf::scene::layer::OVERLAY);
        update_cursor();
    }

    void close_context_menu()
    {
        if (menu_grab)
        {
            menu_grab->ungrab_input();
            menu_grab.reset();
        }

        if (menu)
        {
            wf::scene::remove_child(menu);
            menu.reset();
        }
    }

    void send_to_back(wayfire_toplevel_view v)
    {
        auto view_root = v->get_root_node();
        if (auto parent = dynamic_cast<wf::scene::floating_inner_node_t*>(view_root->parent()))
        {
            auto children = parent->get_children();
            children.erase(std::remove(children.begin(), children.end(), view_root), children.end());
            children.push_back(view_root);
            parent->set_children_list(children);
            wf::scene::update(parent->shared_from_this(), wf::scene::update_flag::CHILDREN_LIST);
        }
    }

    void execute_menu_action(const menu_item_t& item)
    {
        auto v = view.lock();
        close_context_menu();
        if (!v || !item.enabled)
        {
            return;
        }

        switch (item.action)
        {
          case menu_action_t::TOGGLE_MAXIMIZE:
            wf::get_core().default_wm->tile_request(v,
                v->pending_tiled_edges() == wf::TILED_EDGES_ALL ? 0 : wf::TILED_EDGES_ALL);
            break;
          case menu_action_t::MINIMIZE:
            wf::get_core().default_wm->minimize_request(v, true);
            break;
          case menu_action_t::MOVE:
            wf::get_core().default_wm->move_request(v);
            break;
          case menu_action_t::RESIZE:
            wf::get_core().default_wm->resize_request(v, WLR_EDGE_RIGHT | WLR_EDGE_BOTTOM);
            break;
          case menu_action_t::TOGGLE_ABOVE:
            if (v->get_output())
            {
                wf::wm_actions_set_above_state_signal data;
                data.view = v;
                data.above = !v->has_data("wm-actions-above");
                v->get_output()->emit(&data);
            }
            break;
          case menu_action_t::SEND_TO_BACK:
            send_to_back(v);
            break;
          case menu_action_t::TOGGLE_FULLSCREEN:
            wf::get_core().default_wm->fullscreen_request(v, v->get_output(), !v->pending_fullscreen());
            break;
          case menu_action_t::TOGGLE_STICKY:
            v->set_sticky(!v->sticky);
            break;
          case menu_action_t::MOVE_TO_WORKSPACE:
            if (item.workspace && v->get_wset())
            {
                v->get_wset()->move_to_workspace(v, *item.workspace);
            }
            break;
          case menu_action_t::CLOSE:
            v->close();
            break;
          case menu_action_t::NONE:
            break;
        }
    }

    void handle_pointer_enter(wf::pointf_t point) override
    {
        point -= offset;
        current_input = point;
        update_hover(button_at(point));
        update_cursor();
    }

    void handle_pointer_leave() override
    {
        current_input.reset();
        update_hover({});
        if (pressed)
        {
            pressed.reset();
            rebuild();
        }
    }

    void handle_pointer_motion(wf::pointf_t to, uint32_t) override
    {
        to -= offset;
        current_input = to;
        update_hover(button_at(to));
        if (grabbed && !pressed && view.lock())
        {
            grabbed = false;
            wf::get_core().default_wm->move_request(view.lock());
        }

        update_cursor();
    }

    void handle_pointer_motion(wf::pointf_t to, uint32_t time_ms, input_grab_kind_t grab) override
    {
        if (menu && (grab == input_grab_kind_t::EXPLICIT))
        {
            menu->set_hovered(menu->item_at(to));
            return;
        }

        handle_pointer_motion(to, time_ms);
    }

    void handle_pointer_button(const wlr_pointer_button_event& ev) override
    {
        if (!current_input || (ev.button != BTN_LEFT && ev.button != BTN_MIDDLE && ev.button != BTN_RIGHT))
        {
            return;
        }

        if (ev.state == WL_POINTER_BUTTON_STATE_PRESSED)
        {
            auto btn = button_at(*current_input);
            if (btn)
            {
                pressed = btn;
                rebuild();
                return;
            }

            const uint32_t edges = resize_edges(*current_input);
            if (edges && (ev.button == BTN_LEFT))
            {
                if (auto v = view.lock())
                {
                    wf::get_core().default_wm->resize_request(v, edges);
                }

                return;
            }

            if ((ev.button == BTN_RIGHT) && titlebar_at(*current_input))
            {
                open_context_menu();
                return;
            }

            if (double_click_timer.is_connected())
            {
                // Second press of a double-click: maximize on release without
                // arming a move grab (otherwise the window follows the pointer
                // after maximizing).
                double_click_at_release = true;
                return;
            }

            double_click_timer.set_timeout(300, [] () { return false; });
            grabbed = true;
            grab_origin = *current_input;
            return;
        }

        if (double_click_at_release)
        {
            double_click_at_release = false;
            grabbed = false;
            toggle_maximize(WLR_EDGE_LEFT | WLR_EDGE_RIGHT | WLR_EDGE_TOP | WLR_EDGE_BOTTOM);
            return;
        }

        if (pressed)
        {
            auto btn = *pressed;
            pressed.reset();
            rebuild();
            if (button_at(*current_input) == btn)
            {
                handle_button(btn, ev.button);
            }

            return;
        }

        grabbed = false;
    }

    void handle_pointer_button(const wlr_pointer_button_event& ev, input_grab_kind_t grab) override
    {
        if (menu && (grab == input_grab_kind_t::EXPLICIT))
        {
            if (ev.state != WL_POINTER_BUTTON_STATE_PRESSED)
            {
                return;
            }

            if ((ev.button == BTN_LEFT) || (ev.button == BTN_RIGHT))
            {
                const int index = menu->item_at(wf::get_core().get_cursor_position());
                if (index >= 0)
                {
                    execute_menu_action(menu->items[index]);
                } else
                {
                    close_context_menu();
                }
            }

            return;
        }

        handle_pointer_button(ev);
    }

    void handle_keyboard_key(wf::seat_t*, wlr_keyboard_key_event event) override
    {
        if (!menu || (event.state != WL_KEYBOARD_KEY_STATE_PRESSED))
        {
            return;
        }

        switch (event.keycode)
        {
          case KEY_ESC:
            close_context_menu();
            break;
          case KEY_ENTER:
            if ((menu->hovered >= 0) && (menu->hovered < (int)menu->items.size()))
            {
                execute_menu_action(menu->items[menu->hovered]);
            }
            break;
          default:
            break;
        }
    }

    void toggle_maximize(uint32_t edges)
    {
        if (auto v = view.lock())
        {
            uint32_t current = v->pending_tiled_edges();
            if ((current & edges) == edges)
            {
                wf::get_core().default_wm->tile_request(v, current & ~edges);
            } else
            {
                wf::get_core().default_wm->tile_request(v, current | edges);
            }
        }
    }

    void handle_button(button_t btn, uint32_t mouse_button)
    {
        if (auto v = view.lock())
        {
            switch (btn)
            {
              case BUTTON_CLOSE:
                if (mouse_button == BTN_LEFT)
                {
                    v->close();
                }
                break;
              case BUTTON_HIDE:
                if (mouse_button == BTN_LEFT)
                {
                    wf::get_core().default_wm->minimize_request(v, true);
                }
                break;
              case BUTTON_MAXIMIZE:
                if (mouse_button == BTN_LEFT)
                {
                    toggle_maximize(wf::TILED_EDGES_ALL);
                } else if (mouse_button == BTN_MIDDLE)
                {
                    toggle_maximize(WLR_EDGE_TOP | WLR_EDGE_BOTTOM);
                } else if (mouse_button == BTN_RIGHT)
                {
                    toggle_maximize(WLR_EDGE_LEFT | WLR_EDGE_RIGHT);
                }
                break;
              case BUTTON_MENU:
                if ((mouse_button == BTN_LEFT) || (mouse_button == BTN_RIGHT))
                {
                    open_context_menu();
                }
                break;
            }
        }
    }

    void handle_touch_down(uint32_t, int, wf::pointf_t position) override
    {
        position -= offset;
        current_input = position;
        if (auto btn = button_at(position))
        {
            pressed = btn;
            rebuild();
        } else if (auto v = view.lock())
        {
            wf::get_core().default_wm->move_request(v);
        }
    }

    void handle_touch_up(uint32_t, int, wf::pointf_t) override
    {
        if (pressed)
        {
            handle_button(*pressed, BTN_LEFT);
            pressed.reset();
            rebuild();
        }
    }

    void handle_touch_motion(uint32_t, int, wf::pointf_t position) override
    {
        position -= offset;
        current_input = position;
    }
};

class xfce_decorator_t : public wf::custom_data_t
{
    wayfire_toplevel_view view;

  public:
    std::shared_ptr<xfce_decoration_node_t> deco;

    wf::signal::connection_t<wf::view_activated_state_signal> on_view_activated;
    wf::signal::connection_t<wf::view_geometry_changed_signal> on_view_geometry_changed;
    wf::signal::connection_t<wf::view_fullscreen_signal> on_view_fullscreen;
    wf::signal::connection_t<wf::view_tiled_signal> on_view_tiled;

    xfce_decorator_t(wayfire_toplevel_view view, std::shared_ptr<xfwm_theme_t> theme)
    {
        this->view = view;
        deco = std::make_shared<xfce_decoration_node_t>(view, theme);
        deco->resize(wf::dimensions(view->get_pending_geometry()));
        wf::scene::add_back(view->get_surface_root_node(), deco);

        on_view_activated = [this] (auto) { deco->rebuild(); };
        on_view_geometry_changed = [this] (auto) { deco->resize(wf::dimensions(this->view->get_geometry())); };
        on_view_fullscreen = [this] (auto) { deco->resize(wf::dimensions(this->view->get_geometry())); };
        on_view_tiled = [this] (auto) { deco->resize(wf::dimensions(this->view->get_geometry())); };

        view->connect(&on_view_activated);
        view->connect(&on_view_geometry_changed);
        view->connect(&on_view_fullscreen);
        view->connect(&on_view_tiled);
    }

    ~xfce_decorator_t()
    {
        wf::scene::remove_child(deco);
    }

    wf::decoration_margins_t get_margins(const wf::toplevel_state_t& state) const
    {
        return deco->margins_for(state);
    }
};

class wayfire_xfce_decoration : public wf::plugin_interface_t
{
    wf::view_matcher_t ignore_views{"xfce-decor/ignore_views"};
    wf::view_matcher_t forced_views{"xfce-decor/forced_views"};
    wf::option_wrapper_t<std::string> fallback_theme{"xfce-decor/fallback_theme"};
    wf::option_wrapper_t<bool> reload_on_xfconf_change{"xfce-decor/reload_on_xfconf_change"};
    wf::option_wrapper_t<bool> force_app_icon{"xfce-decor/force_app_icon"};
    wf::option_wrapper_t<bool> sync_style_with_theme{"xfce-decor/sync_style_with_theme"};
    std::shared_ptr<xfwm_theme_t> theme;
    wf::wl_timer<false> theme_poll_timer;
    std::string observed_theme_name;
    std::string observed_gtk_theme_name;
    std::string observed_icon_theme_name;
    std::string observed_interface_font_name;
    bool observed_borderless_maximize = false;
    bool observed_titleless_maximize = false;
    gulong xfconf_handler = 0;
    XfconfChannel *channel = nullptr;

    wf::signal::connection_t<wf::txn::new_transaction_signal> on_new_tx =
        [=] (wf::txn::new_transaction_signal *ev)
    {
        for (const auto& obj : ev->tx->get_objects())
        {
            if (auto toplevel = std::dynamic_pointer_cast<wf::toplevel_t>(obj))
            {
                if (auto deco = toplevel->get_data<xfce_decorator_t>())
                {
                    toplevel->pending().margins = deco->get_margins(toplevel->pending());
                    continue;
                }

                if (toplevel->current().mapped || !toplevel->pending().mapped)
                {
                    continue;
                }

                auto view = wf::find_view_for_toplevel(toplevel);
                if (view && should_decorate_view(view))
                {
                    add_decoration(view);
                }
            }
        }
    };

    wf::signal::connection_t<wf::view_decoration_state_updated_signal> on_decoration_state_changed =
        [=] (wf::view_decoration_state_updated_signal *ev)
    {
        update_view_decoration(ev->view);
    };

    wf::signal::connection_t<wf::view_tiled_signal> on_view_tiled =
        [=] (wf::view_tiled_signal *ev)
    {
        update_view_decoration(ev->view);
    };

  public:
    void init() override
    {
        force_app_icon.set_callback([=] () { reload_theme(); });
        sync_style_with_theme.set_callback([=] () { reload_theme(); });
        reload_theme();
        observed_theme_name = read_configured_theme_name();
        observed_gtk_theme_name = read_gtk_theme_name();
        observed_icon_theme_name = read_icon_theme_name();
        observed_interface_font_name = read_interface_font_name();
        observed_borderless_maximize = read_xfwm_bool("borderless_maximize", true);
        observed_titleless_maximize = read_xfwm_bool("titleless_maximize", false);
        setup_xfconf_watch();
        schedule_theme_poll();
        wf::get_core().connect(&on_decoration_state_changed);
        wf::get_core().tx_manager->connect(&on_new_tx);
        wf::get_core().connect(&on_view_tiled);
        for (auto& view : wf::get_core().get_all_views())
        {
            update_view_decoration(view);
        }
    }

    void fini() override
    {
        theme_poll_timer.disconnect();
        if (channel && xfconf_handler)
        {
            g_signal_handler_disconnect(channel, xfconf_handler);
            xfconf_handler = 0;
        }

        for (auto view : wf::get_core().get_all_views())
        {
            if (auto toplevel = wf::toplevel_cast(view))
            {
                remove_decoration(toplevel);
                wf::get_core().tx_manager->schedule_object(toplevel->toplevel());
            }
        }
    }

    std::string read_configured_theme_name() const
    {
        GError *error = nullptr;
        if (!xfconf_init(&error))
        {
            if (error)
            {
                g_error_free(error);
            }

            return fallback_theme.value().empty() ? DEFAULT_THEME : fallback_theme.value();
        }

        auto xfwm_channel = xfconf_channel_get(XFWM4_CHANNEL);
        if (!xfwm_channel)
        {
            return fallback_theme.value().empty() ? DEFAULT_THEME : fallback_theme.value();
        }

        gchar *str = xfconf_channel_get_string(xfwm_channel, "/general/theme", nullptr);
        std::string result = str ? str : (fallback_theme.value().empty() ? DEFAULT_THEME : fallback_theme.value());
        if (str)
        {
            g_free(str);
        }

        return result;
    }

    std::string read_gtk_theme_name() const
    {
        return read_current_gtk_theme_name();
    }

    std::string read_icon_theme_name() const
    {
        return read_current_icon_theme_name();
    }

    std::string read_interface_font_name() const
    {
        return read_current_interface_font_name();
    }

    bool read_xfwm_bool(const std::string& key, bool fallback) const
    {
        GError *error = nullptr;
        if (!xfconf_init(&error))
        {
            if (error)
            {
                g_error_free(error);
            }

            return fallback;
        }

        auto xfwm_channel = xfconf_channel_get(XFWM4_CHANNEL);
        if (!xfwm_channel)
        {
            return fallback;
        }

        const auto property = "/general/" + key;
        return xfconf_channel_get_bool(xfwm_channel, property.c_str(), fallback);
    }

    // Dispatch pending GLib/DBus events so xfconf channel caches pick up
    // external changes. Bounded to avoid spinning on a perpetually-ready source.
    void pump_glib_events()
    {
        for (int i = 0; (i < 64) && g_main_context_pending(nullptr); i++)
        {
            g_main_context_iteration(nullptr, FALSE);
        }
    }

    void schedule_theme_poll()
    {
        if (!reload_on_xfconf_change)
        {
            return;
        }

        theme_poll_timer.disconnect();
        theme_poll_timer.set_timeout(1000, [=] ()
        {
            // Wayfire runs no GLib main loop, so XfconfChannel caches are never
            // refreshed by the DBus property-changed signal and the reads below
            // return stale values until a compositor restart. Pump any pending
            // GLib events first so xfconf-backed settings (borderless_maximize,
            // titleless_maximize, xfwm theme, etc.) reflect their current value.
            pump_glib_events();
            const auto next = read_configured_theme_name();
            const auto next_gtk = read_gtk_theme_name();
            const auto next_icon = read_icon_theme_name();
            const auto next_font = read_interface_font_name();
            const auto next_borderless = read_xfwm_bool("borderless_maximize", true);
            const auto next_titleless = read_xfwm_bool("titleless_maximize", false);
            if ((next != observed_theme_name) ||
                (next_gtk != observed_gtk_theme_name) ||
                (next_icon != observed_icon_theme_name) ||
                (next_font != observed_interface_font_name) ||
                (next_borderless != observed_borderless_maximize) ||
                (next_titleless != observed_titleless_maximize))
            {
                observed_theme_name = next;
                observed_gtk_theme_name = next_gtk;
                observed_icon_theme_name = next_icon;
                observed_interface_font_name = next_font;
                observed_borderless_maximize = next_borderless;
                observed_titleless_maximize = next_titleless;
                reload_theme();
            }

            schedule_theme_poll();
        });
    }

    void setup_xfconf_watch()
    {
        if (!reload_on_xfconf_change)
        {
            return;
        }

        GError *error = nullptr;
        if (!xfconf_init(&error))
        {
            if (error)
            {
                g_error_free(error);
            }

            return;
        }

        channel = xfconf_channel_get(XFWM4_CHANNEL);
        if (!channel)
        {
            return;
        }

        xfconf_handler = g_signal_connect(channel, "property-changed",
            G_CALLBACK(+[] (XfconfChannel*, const gchar *property, const GValue*, gpointer data)
        {
            auto self = static_cast<wayfire_xfce_decoration*>(data);
            if (property && g_str_has_prefix(property, "/general/"))
            {
                self->reload_theme();
            }
        }), this);
    }

    void reload_theme()
    {
        observed_theme_name = read_configured_theme_name();
        observed_gtk_theme_name = read_gtk_theme_name();
        observed_icon_theme_name = read_icon_theme_name();
        observed_interface_font_name = read_interface_font_name();
        observed_borderless_maximize = read_xfwm_bool("borderless_maximize", true);
        observed_titleless_maximize = read_xfwm_bool("titleless_maximize", false);
        theme = xfwm_theme_t::load(fallback_theme.value(), sync_style_with_theme.value());
        theme->show_app_icon = theme->show_app_icon || force_app_icon.value();
        refresh_decorated_views_after_theme_change();
    }

    void refresh_decorated_views_after_theme_change()
    {
        for (auto view : wf::get_core().get_all_views())
        {
            if (auto toplevel = wf::toplevel_cast(view))
            {
                auto state = toplevel->toplevel();
                if (auto deco = state->get_data<xfce_decorator_t>())
                {
                    deco->deco->set_theme(theme);
                    state->pending().margins = deco->get_margins(state->pending());
                    deco->deco->resize(wf::dimensions(state->pending().geometry));
                    wf::get_core().tx_manager->schedule_object(state);
                }
            }
        }
    }

    bool should_decorate_view(wayfire_toplevel_view view)
    {
        return !ignore_views.matches(view) &&
               (forced_views.matches(view) || view->should_be_decorated());
    }

    bool is_decorated(const std::shared_ptr<wf::toplevel_t>& toplevel)
    {
        return toplevel->has_data<xfce_decorator_t>();
    }

    void add_decoration(wayfire_toplevel_view view)
    {
        auto toplevel = view->toplevel();
        toplevel->store_data(std::make_unique<xfce_decorator_t>(view, theme));
        auto deco = toplevel->get_data<xfce_decorator_t>();
        auto& pending = toplevel->pending();
        pending.margins = deco->get_margins(pending);
        if (!pending.fullscreen && !pending.tiled_edges)
        {
            pending.geometry = wf::expand_geometry_by_margins(pending.geometry, pending.margins);
            if (view->get_output())
            {
                pending.geometry = wf::clamp(pending.geometry, view->get_output()->workarea->get_workarea());
            }
        }

        deco->deco->resize(wf::dimensions(pending.geometry));
    }

    void remove_decoration(wayfire_toplevel_view view)
    {
        view->toplevel()->erase_data<xfce_decorator_t>();
        auto& pending = view->toplevel()->pending();
        if (!pending.fullscreen && !pending.tiled_edges)
        {
            pending.geometry = wf::shrink_geometry_by_margins(pending.geometry, pending.margins);
        }

        pending.margins = {0, 0, 0, 0};
    }

    void update_view_decoration(wayfire_view view)
    {
        if (auto toplevel = wf::toplevel_cast(view))
        {
            const bool wants_decoration = should_decorate_view(toplevel);
            if (wants_decoration != is_decorated(toplevel->toplevel()))
            {
                if (wants_decoration)
                {
                    add_decoration(toplevel);
                } else
                {
                    remove_decoration(toplevel);
                }

                wf::get_core().tx_manager->schedule_object(toplevel->toplevel());
            }
        }
    }
};
}
}

DECLARE_WAYFIRE_PLUGIN(wf::xfce_decor::wayfire_xfce_decoration);
