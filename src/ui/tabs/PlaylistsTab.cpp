#include "ui/tabs/PlaylistsTab.hpp"

#include <gtkmm/adjustment.h>
#include <gtkmm/button.h>
#include <gtkmm/listboxrow.h>

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>

#include "core/Covers.hpp"
#include "core/Library.hpp"
#include "core/Player.hpp"
#include "i18n/I18n.hpp"
#include "ui/Menus.hpp"
#include "ui/Nav.hpp"
#include "ui/widgets/Dnd.hpp"
#include "util/Format.hpp"
#include "util/Settings.hpp"

namespace dp::ui {

namespace {
enum SortColumn : guint { ByName, ByCount, ByDuration, ByCreated, ByUpdated, Custom };

constexpr std::string_view kPlaylistDragPrefix = "playlist:";

struct SortOption {
    const char* value;
    const char* label;
};

constexpr std::array kSortOptions{
    SortOption{"name", "playlists.sort_name"},
    SortOption{"count", "playlists.sort_count"},
    SortOption{"duration", "playlists.sort_duration"},
    SortOption{"created", "playlists.sort_created"},
    SortOption{"updated", "playlists.sort_updated"},
    SortOption{"custom", "playlists.sort_custom"},
};

std::vector<Glib::ustring> sort_labels() {
    std::vector<Glib::ustring> labels;
    labels.reserve(kSortOptions.size());
    for (const auto& option : kSortOptions) {
        labels.emplace_back(tr(option.label));
    }
    return labels;
}

struct PlaylistStats {
    size_t count;
    uint64_t duration;
    uint64_t created_at = 0;
    uint64_t updated_at = 0;
    std::optional<int64_t> display_order = std::nullopt;
};

/// a playlist row; `name` empty — the whole library.
class PlaylistRow : public Gtk::ListBoxRow {
   public:
    std::string name;
    std::string search;
    PlaylistStats stats{};
};

int compare_playlists(const PlaylistRow& a, const PlaylistRow& b, guint column, bool reverse) {
    if (a.name.empty() || b.name.empty()) {
        return b.name.empty() - a.name.empty();
    }
    if (column == Custom) {
        reverse = false;
    }
    const auto compare_number = [reverse](auto left, auto right) {
        const int order = (left > right) - (left < right);
        return reverse ? -order : order;
    };
    const auto compare_date = [compare_number](uint64_t left, uint64_t right) {
        if (left == 0 || right == 0) {
            return (left == 0) - (right == 0);
        }
        return compare_number(left, right);
    };
    int order = 0;
    switch (column) {
        case ByName:
            break;
        case ByCount:
            order = compare_number(a.stats.count, b.stats.count);
            break;
        case ByDuration:
            order = compare_number(a.stats.duration, b.stats.duration);
            break;
        case ByCreated:
            order = compare_date(a.stats.created_at, b.stats.created_at);
            break;
        case ByUpdated:
            order = compare_date(a.stats.updated_at, b.stats.updated_at);
            break;
        case Custom:
            if (!a.stats.display_order || !b.stats.display_order) {
                order = b.stats.display_order.has_value() - a.stats.display_order.has_value();
            } else {
                order = compare_number(*a.stats.display_order, *b.stats.display_order);
            }
            break;
    }
    if (order != 0) {
        return order;
    }
    const auto& first = reverse ? b.name : a.name;
    const auto& second = reverse ? a.name : b.name;
    order = g_utf8_collate(first.c_str(), second.c_str());
    return order != 0 ? order : first.compare(second);
}

}  // namespace

std::string PlaylistsTab::title() const {
    return tr("page.playlists");
}

PlaylistsTab::PlaylistsTab() : sort_(sort_labels()) {
    auto* bar = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
    bar->add_css_class("toolbar");
    search_.set_placeholder_text(tr("playlists.search"));
    search_.set_hexpand(true);
    bar->append(search_);

    auto& settings = Settings::get();
    const auto saved_sort = settings.str(key::playlist_sort);
    const auto selected =
        std::find_if(kSortOptions.begin(), kSortOptions.end(),
                     [&](const auto& option) { return saved_sort == option.value; });
    if (selected != kSortOptions.end()) {
        sort_.set_selected(static_cast<guint>(selected - kSortOptions.begin()));
    }
    bar->append(sort_);
    reverse_order_.set_icon_name("view-sort-descending-symbolic");
    reverse_order_.set_tooltip_text(tr("sort.descending"));
    reverse_order_.set_active(settings.boolean(key::playlist_sort_descending, false));
    bar->append(reverse_order_);

    auto* reindex = icon_button("view-refresh-symbolic", tr("playlists.reindex"));
    reindex->signal_clicked().connect(
        [] { Library::get().index_dir_async(Settings::get().str(key::music_dir)); });
    bar->append(*reindex);
    auto* add = Gtk::make_managed<Gtk::Button>("+");
    add->set_tooltip_text(tr("playlists.new"));
    add->add_css_class("plus-button");
    add->add_css_class("suggested-action");
    add->signal_clicked().connect([] { nav().open_editor(""); });
    bar->append(*add);
    append(*bar);

    list_.add_css_class("plain-list");
    list_.set_selection_mode(Gtk::SelectionMode::NONE);
    list_.set_activate_on_single_click(true);
    list_.signal_row_activated().connect([](Gtk::ListBoxRow* row) {
        if (auto* r = dynamic_cast<PlaylistRow*>(row)) {
            nav().open_playlist(r->name);
        }
    });
    list_.set_filter_func([this](Gtk::ListBoxRow* row) {
        auto* r = dynamic_cast<PlaylistRow*>(row);
        return !r || fmt::contains_ci(r->search, search_.get_text());
    });
    list_.set_sort_func([this](Gtk::ListBoxRow* a, Gtk::ListBoxRow* b) {
        return compare_playlists(static_cast<const PlaylistRow&>(*a),
                                 static_cast<const PlaylistRow&>(*b), sort_.get_selected(),
                                 reverse_order_.get_active());
    });
    sort_.property_selected().signal_changed().connect([this] {
        const auto value = sort_.get_selected();
        if (value < kSortOptions.size()) {
            Settings::get().set(key::playlist_sort, kSortOptions[value].value);
        }
        update_sort_controls();
        list_.invalidate_sort();
    });
    reverse_order_.signal_toggled().connect([this] {
        Settings::get().set_bool(key::playlist_sort_descending, reverse_order_.get_active());
        list_.invalidate_sort();
    });
    search_.signal_search_changed().connect([this] { list_.invalidate_filter(); });
    scroll_.set_child(list_);
    drop_on_list(
        scroll_,
        [this](const std::string& payload, const Gtk::ListBoxRow* row, bool after) {
            if (!payload.starts_with(kPlaylistDragPrefix)) {
                return false;
            }
            auto from = payload.substr(kPlaylistDragPrefix.size());
            const auto& target = static_cast<const PlaylistRow*>(row)->name;
            if (from.empty() || from == target) {
                return false;
            }
            // Saving rebuilds the rows. Let GTK finish the drop first.
            defer([this, from = std::move(from), target, after] {
                move_playlist(from, target, after);
            });
            return true;
        },
        false, [this](const Gtk::ListBoxRow& row) {
            return sort_.get_selected() == Custom &&
                   !static_cast<const PlaylistRow&>(row).name.empty();
        });
    scroll_.set_vexpand(true);
    append(scroll_);

    empty_.set_text(tr("playlists.empty"));
    empty_.add_css_class("muted");
    empty_.set_margin(24);
    empty_.set_wrap(true);
    append(empty_);

    Library::get().signal_changed().connect(sigc::mem_fun(*this, &PlaylistsTab::rebuild));
    Player::get().signal_track_changed().connect(sigc::mem_fun(*this, &PlaylistsTab::rebuild));
    update_sort_controls();
    rebuild();
}

void PlaylistsTab::update_sort_controls() {
    const bool custom = sort_.get_selected() == Custom;
    reverse_order_.set_sensitive(!custom);
    sort_.set_tooltip_text(tr(custom ? "playlists.sort_custom_hint" : "playlists.sort_tooltip"));
}

void PlaylistsTab::move_playlist(const std::string& from, const std::string& target, bool after) {
    if (sort_.get_selected() != Custom) {
        return;
    }
    std::vector<std::string> names;
    // The sorted indexes include rows hidden by the search filter.
    for (int i = 0; auto* widget = list_.get_row_at_index(i); ++i) {
        const auto& row = static_cast<const PlaylistRow&>(*widget);
        if (!row.name.empty()) {
            names.push_back(row.name);
        }
    }
    const auto source = std::find(names.begin(), names.end(), from);
    const auto anchor = std::find(names.begin(), names.end(), target);
    if (source == names.end() || anchor == names.end()) {
        return;
    }
    const auto insertion = anchor + after;
    if (insertion == source || insertion == source + 1) {
        return;
    }
    if (source < insertion) {
        std::rotate(source, source + 1, insertion);
    } else {
        std::rotate(insertion, source, source + 1);
    }
    const auto scroll = scroll_.get_vadjustment()->get_value();
    Library::get().save_playlist_order(names);
    defer([this, scroll] { scroll_.get_vadjustment()->set_value(scroll); });
}

void PlaylistsTab::rebuild() {
    while (auto* child = list_.get_first_child()) {
        list_.remove(*child);
    }
    auto& lib = Library::get();
    const std::string playing_queue =
        Player::get().state().has_track ? Player::get().queue_name() : "";

    auto add_row = [&](const std::string& name, const std::string& display, PlaylistStats stats,
                       const std::string& cover, int64_t first_track) {
        auto* row = Gtk::make_managed<PlaylistRow>();
        row->name = name;
        row->search = display;
        row->stats = stats;
        row->add_css_class("playlist-row");
        auto* box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 14);
        auto* cv = Gtk::make_managed<CoverView>(48);
        // no own cover — the first song's.
        cv->set_file_async(cover, first_track);
        box->append(*cv);
        auto* text = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 2);
        text->set_valign(Gtk::Align::CENTER);
        text->set_hexpand(true);
        auto* title = make_label(display, "playlist-name");
        text->append(*title);
        text->append(*make_label(
            tr("playlists.stats", {std::to_string(stats.count), fmt::duration(stats.duration)}),
            "muted"));
        box->append(*text);
        if (!playing_queue.empty() && playing_queue == display) {
            row->add_css_class("playing");
            auto* mark = Gtk::make_managed<Gtk::Image>();
            mark->set_from_icon_name("media-playback-start-symbolic");
            mark->add_css_class("accent");
            box->append(*mark);
        }
        row->set_child(*box);
        if (!name.empty()) {
            drag_source(*row, [this, name] {
                return sort_.get_selected() == Custom ? std::string(kPlaylistDragPrefix) + name : "";
            });
        }
        on_context_menu(*row, [this, name, display] {
            std::vector<MenuItem> items;
            auto ids = [name] {
                if (name.empty()) {
                    std::vector<int64_t> out;
                    for (const auto& t : Library::get().tracks()) {
                        out.push_back(t.id);
                    }
                    return out;
                }
                const auto* p = Library::get().playlist(name);
                return p ? p->tracks : std::vector<int64_t>{};
            };
            items.push_back(
                {tr("action.play"), [ids, name] { nav().play_playlist(name, ids(), 0); }});
            items.push_back({tr("action.open"), [name] { nav().open_playlist(name); }});
            append_queue_items(items, ids, display);
            if (!name.empty()) {
                items.push_back({tr("action.edit"), [name] { nav().open_editor(name); }});
                items.push_back(
                    {tr("action.export"), [name] { nav().open_export_playlists({name}); }});
                items.push_back({tr("action.delete"),
                                 [this, name] {
                                     if (auto* w = window_of(*this)) {
                                         confirm(*w, tr("playlists.confirm_delete", {name}),
                                                 tr("action.delete"),
                                                 [name] { Library::get().remove_playlist(name); });
                                     }
                                 },
                                 "destructive", true});
                append_mod_items(items, UI_PLACE_PLAYLIST, 0);
            }
            return items;
        });
        list_.append(*row);
    };

    std::vector<int64_t> all;
    all.reserve(lib.tracks().size());
    for (const auto& t : lib.tracks()) {
        all.push_back(t.id);
    }
    add_row("", tr("playlists.all_songs"), {all.size(), lib.total_duration(all)}, "", 0);
    for (const auto& p : lib.playlists()) {
        const PlaylistStats stats{p.tracks.size(), lib.total_duration(p.tracks), p.created_at,
                                  p.updated_at, p.display_order};
        add_row(p.name, p.name, stats, p.cover, p.tracks.empty() ? 0 : p.tracks.front());
    }
    empty_.set_visible(lib.playlists().empty());
}

}  // namespace dp::ui
