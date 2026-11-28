// drag-and-drop inside the app's lists. The payload is a string:
//   "row:<index>"  — a row of the same list (reordering),
//   "track:<id>"   — a library song (from a pool / another list).
// Drop targets highlight the row under the pointer (`drop-above` /
// `drop-below`) and report where the drop landed.
#pragma once

#include <gtkmm/listbox.h>
#include <gtkmm/scrolledwindow.h>

#include <functional>
#include <string>

namespace dp::ui {

/// makes `w` draggable; an empty payload cancels the drag.
void drag_source(Gtk::Widget& w, std::function<std::string()> payload);

/// Enables drops and edge scrolling for the Gtk::ListBox already inside `scroll`.
/// `after` denotes the lower half of the row. With `allow_append`, a null row
/// denotes an empty part of the list and the drop can append to it.
/// `accept_row` can exclude rows from drop highlighting and targeting.
void drop_on_list(
    Gtk::ScrolledWindow& scroll,
    std::function<bool(const std::string& payload, const Gtk::ListBoxRow* row, bool after)> on_drop,
    bool allow_append = false,
    std::function<bool(const Gtk::ListBoxRow&)> accept_row = {});

/// "row:12" → 12 for prefix "row:"; -1 if the payload has another prefix.
long payload_num(const std::string& payload, const std::string& prefix);

}  // namespace dp::ui
