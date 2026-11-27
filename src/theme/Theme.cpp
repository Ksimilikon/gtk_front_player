#include "theme/Theme.hpp"

#include <fontconfig/fontconfig.h>
#include <gdkmm/display.h>
#include <gtkmm/settings.h>
#include <gtkmm/stylecontext.h>
#include <pango/pangocairo.h>
#include <pango/pangofc-fontmap.h>
#include <pangomm/fontdescription.h>

#include <fstream>
#include <sstream>

#include "util/Format.hpp"
#include "util/Log.hpp"
#include "util/Settings.hpp"

namespace dp {

namespace fs = std::filesystem;

// the family of the bundled pixel font (data/fonts/TerminusTTF*.ttf).
static constexpr const char* kPixelFamily = "Terminus (TTF)";

// the built-in dark theme: black with a green accent.
static const std::map<std::string, std::string> kDark = {
    {"name", "Dark"},           {"bg", "#000000"},     {"surface", "#0c0c0c"},
    {"surface_alt", "#161616"}, {"border", "#232323"}, {"text", "#e9e9e9"},
    {"muted", "#8b8b8b"},       {"accent", "#1ed760"}, {"accent_text", "#000000"},
    {"warning", "#f5c400"},     {"error", "#ff4d4f"},
};

Theme& Theme::get() {
    static Theme t;
    return t;
}

std::map<std::string, std::string> Theme::parse(const fs::path& file) {
    std::map<std::string, std::string> out;
    std::ifstream in(file);
    std::string line;
    while (std::getline(in, line)) {
        const std::string t = fmt::trim(line);
        if (t.empty() || t[0] == '#') {
            continue;
        }
        const auto eq = t.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        out[fmt::trim(t.substr(0, eq))] = fmt::trim(t.substr(eq + 1));
    }
    return out;
}

void Theme::apply(const fs::path& dir, const std::string& id) {
    dir_ = dir;
    std::error_code ec;
    id_ = fs::exists(dir / (id + ".theme"), ec) ? id : "dark";
    tokens_ = kDark;
    for (auto& [k, v] : parse(dir / (id_ + ".theme"))) {
        tokens_[k] = v;
    }
    theme_tokens_ = tokens_;
    // the user's palette goes over the theme.
    for (const auto& t : tokens()) {
        if (auto v = Settings::get().str("color." + t); !v.empty()) {
            tokens_[t] = v;
        }
    }

    // fonts: {{font}} for the UI, {{mono}} for captions and numbers.
    if (font() == "pixel") {
        tokens_["font"] = tokens_["mono"] = "\"" + std::string(kPixelFamily) + "\", monospace";
    } else {
        Glib::ustring sys = Gtk::Settings::get_default()->property_gtk_font_name().get_value();
        const std::string family =
            sys.empty() ? "sans-serif" : Pango::FontDescription(sys).get_family().raw();
        tokens_["font"] = "\"" + family + "\", sans-serif";
        tokens_["mono"] = "monospace";
    }

    std::ifstream in(dir / "style.css");
    std::stringstream ss;
    ss << in.rdbuf();
    std::string css = ss.str();
    if (css.empty()) {
        Log::get().warn("theme", "style.css not found in " + dir.string());
    }
    for (size_t pos = css.find("{{"); pos != std::string::npos; pos = css.find("{{", pos)) {
        const auto end = css.find("}}", pos);
        if (end == std::string::npos) {
            break;
        }
        const std::string token = css.substr(pos + 2, end - pos - 2);
        const auto it = tokens_.find(token);
        const std::string value = it != tokens_.end() ? it->second : "#ff00ff";
        css.replace(pos, end - pos + 2, value);
        pos += value.size();
    }

    auto display = Gdk::Display::get_default();
    if (!provider_) {
        provider_ = Gtk::CssProvider::create();
        provider_->signal_parsing_error().connect(
            [](const Glib::RefPtr<const Gtk::CssSection>& section, const Glib::Error& e) {
                Log::get().warn(
                    "theme",
                    "css:" + std::to_string(section->get_start_location().get_lines() + 1) + ": " +
                        e.what());
            });
        Gtk::StyleProvider::add_provider_for_display(display, provider_,
                                                     GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }
    // the base GTK theme in its dark variant, so whatever the stylesheet
    // doesn't cover still looks dark.
    auto settings = Gtk::Settings::get_for_display(display);
#if GTK_CHECK_VERSION(4, 20, 0)
    g_object_set(settings->gobj(), "gtk-interface-color-scheme", GTK_INTERFACE_COLOR_SCHEME_DARK,
                 nullptr);
#else
    settings->property_gtk_application_prefer_dark_theme() = true;
#endif
    provider_->load_from_string(css);
    changed_.emit();
}

const std::vector<FontInfo>& Theme::fonts() {
    static const std::vector<FontInfo> list = {{"pixel", "font.pixel"}, {"system", "font.system"}};
    return list;
}

void Theme::register_fonts(const std::filesystem::path& dir) {
    std::error_code ec;
    bool added = false;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const auto ext = e.path().extension();
        if (ext != ".ttf" && ext != ".otf") {
            continue;
        }
        added |= FcConfigAppFontAddFile(nullptr,
                                        reinterpret_cast<const FcChar8*>(e.path().c_str())) != 0;
    }
    // the font map was created before: let it see the new fonts.
    if (added) {
        pango_fc_font_map_config_changed(PANGO_FC_FONT_MAP(pango_cairo_font_map_get_default()));
    }
}

std::string Theme::font() const {
    return Settings::get().str("font", "pixel");
}

void Theme::set_font(const std::string& id) {
    Settings::get().set("font", id);
    apply(dir_, id_);
}

const std::vector<std::string>& Theme::tokens() {
    static const std::vector<std::string> list = {"accent",      "accent_text", "bg",   "surface",
                                                  "surface_alt", "border",      "text", "muted",
                                                  "warning",     "error"};
    return list;
}

std::string Theme::theme_value(const std::string& token) const {
    const auto it = theme_tokens_.find(token);
    return it != theme_tokens_.end() ? it->second : "#ff00ff";
}

void Theme::set_override(const std::string& token, const std::string& value) {
    Settings::get().set("color." + token, value);
    apply(dir_, id_);
}

void Theme::reset_overrides() {
    for (const auto& t : tokens()) {
        Settings::get().set("color." + t, "");
    }
    apply(dir_, id_);
}

Gdk::RGBA Theme::color(const std::string& token) const {
    const auto it = tokens_.find(token);
    if (it != tokens_.end()) {
        return Gdk::RGBA(it->second);
    }
    const auto d = kDark.find(token);
    return Gdk::RGBA(d != kDark.end() ? d->second : "#ff00ff");
}

std::vector<ThemeInfo> Theme::available() const {
    std::vector<ThemeInfo> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir_, ec)) {
        if (e.path().extension() != ".theme") {
            continue;
        }
        const auto t = parse(e.path());
        const auto name = t.find("name");
        out.push_back(
            {e.path().stem().string(), name != t.end() ? name->second : e.path().stem().string()});
    }
    if (out.empty()) {
        out.push_back({"dark", "Dark"});
    }
    return out;
}

}  // namespace dp
