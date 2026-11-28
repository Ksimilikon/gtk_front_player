#include "ui/widgets/Dnd.hpp"

#include <gdkmm/contentprovider.h>
#include <gdkmm/frameclock.h>
#include <gtkmm/adjustment.h>
#include <gtkmm/dragsource.h>
#include <gtkmm/droptarget.h>
#include <gtkmm/viewport.h>
#include <gtkmm/widgetpaintable.h>
#include <sigc++/adaptors/track_obj.h>

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <optional>
#include <utility>

namespace dp::ui {

using StrValue = Glib::Value<Glib::ustring>;

void drag_source(Gtk::Widget& w, std::function<std::string()> payload) {
    auto src = Gtk::DragSource::create();
    src->set_actions(Gdk::DragAction::MOVE | Gdk::DragAction::COPY);
    src->signal_prepare().connect(
        [payload](double, double) -> Glib::RefPtr<Gdk::ContentProvider> {
            const auto value = payload();
            if (value.empty()) {
                return {};
            }
            StrValue v;
            v.init(StrValue::value_type());
            v.set(value);
            return Gdk::ContentProvider::create(v);
        },
        false);
    src->signal_drag_begin().connect(sigc::track_obj(
        [&w, s = src.get()](const Glib::RefPtr<Gdk::Drag>&) {
            // the row itself follows the pointer.
            s->set_icon(Gtk::WidgetPaintable::create(w), 16, 16);
            w.add_css_class("dragging");
        },
        w));
    // GDK can finish the drag after the drop has rebuilt and destroyed this row.
    src->signal_drag_end().connect(sigc::track_obj(
        [&w](const Glib::RefPtr<Gdk::Drag>&, bool) { w.remove_css_class("dragging"); }, w));
    w.add_controller(src);
}

namespace {

constexpr double kScrollEdge = 60;
constexpr double kMaxScrollSpeed = 1440;  // pixels per second

struct DropPosition {
    Gtk::ListBoxRow* row;
    bool after;
};

class ListDrop : public std::enable_shared_from_this<ListDrop> {
   public:
    ListDrop(Gtk::Widget& viewport, Gtk::ScrolledWindow& scroll, Gtk::ListBox& list,
             bool allow_append, std::function<bool(const Gtk::ListBoxRow&)> accept_row)
        : viewport_(viewport), scroll_(scroll), list_(list), allow_append_(allow_append),
          accept_row_(std::move(accept_row)) {
        g_weak_ref_init(&marked_row_, nullptr);
    }

    ~ListDrop() { g_weak_ref_clear(&marked_row_); }

    Gdk::DragAction motion(double x, double y) {
        x_ = x;
        y_ = y;
        const auto position = locate(x, y);
        mark(position);
        if (speed() != 0 && !tick_) {
            tick_ = viewport_.add_tick_callback(sigc::track_obj(
                [self = shared_from_this()](const auto& clock) {
                    return self->scroll_frame(clock->get_frame_time());
                },
                scroll_, list_));
        }
        return position ? Gdk::DragAction::MOVE : Gdk::DragAction{};
    }

    std::optional<DropPosition> locate(double x, double y) {
        if (!inside(x, y)) {
            return std::nullopt;
        }
        const auto point = GRAPHENE_POINT_INIT(static_cast<float>(x), static_cast<float>(y));
        graphene_point_t in_list;
        if (gtk_widget_compute_point(viewport_.gobj(), GTK_WIDGET(list_.gobj()), &point,
                                     &in_list) &&
            in_list.y >= 0 && in_list.y < list_.get_height()) {
            if (auto* row = list_.get_row_at_y(static_cast<int>(in_list.y))) {
                if (accept_row_ && !accept_row_(*row)) {
                    return std::nullopt;
                }
                graphene_point_t in_row;
                if (gtk_widget_compute_point(viewport_.gobj(), GTK_WIDGET(row->gobj()), &point,
                                             &in_row)) {
                    return DropPosition{row, in_row.y > row->get_height() / 2.0};
                }
            }
        }
        if (allow_append_) {
            return DropPosition{nullptr, false};
        }
        return std::nullopt;
    }

    void stop() {
        if (const auto tick = std::exchange(tick_, 0)) {
            viewport_.remove_tick_callback(tick);
        }
        last_frame_ = 0;
        mark(std::nullopt);
    }

   private:
    bool inside(double x, double y) const {
        return x >= 0 && y >= 0 && x < viewport_.get_width() && y < viewport_.get_height();
    }

    double speed() const {
        if (!inside(x_, y_)) {
            return 0;
        }
        const double height = viewport_.get_height();
        const double edge = std::min(kScrollEdge, height / 2);
        if (y_ < edge) {
            return -kMaxScrollSpeed * (edge - y_) / edge;
        }
        if (y_ > height - edge) {
            return kMaxScrollSpeed * (y_ - (height - edge)) / edge;
        }
        return 0;
    }

    bool scroll_frame(gint64 time) {
        mark(locate(x_, y_));
        const double velocity = speed();
        auto adjustment = scroll_.get_vadjustment();
        const double lower = adjustment->get_lower();
        const double upper = std::max(lower, adjustment->get_upper() - adjustment->get_page_size());
        const double value = adjustment->get_value();
        if (velocity == 0 || (velocity < 0 && value <= lower) || (velocity > 0 && value >= upper)) {
            tick_ = 0;
            last_frame_ = 0;
            return false;
        }
        if (last_frame_ != 0) {
            const double seconds = std::clamp((time - last_frame_) / 1'000'000.0, 0.0, 0.05);
            adjustment->set_value(std::clamp(value + velocity * seconds, lower, upper));
        }
        last_frame_ = time;
        return true;
    }

    void mark(const std::optional<DropPosition>& position) {
        const auto previous = std::unique_ptr<GObject, decltype(&g_object_unref)>(
            static_cast<GObject*>(g_weak_ref_get(&marked_row_)), g_object_unref);
        auto* next = position && position->row ? G_OBJECT(position->row->gobj()) : nullptr;
        const bool after = position && position->after;
        if (previous.get() != next || after != marked_after_) {
            if (previous) {
                gtk_widget_remove_css_class(GTK_WIDGET(previous.get()), "drop-above");
                gtk_widget_remove_css_class(GTK_WIDGET(previous.get()), "drop-below");
            }
            if (next) {
                gtk_widget_add_css_class(GTK_WIDGET(next), after ? "drop-below" : "drop-above");
            }
            g_weak_ref_set(&marked_row_, next);
            marked_after_ = after;
        }
        if (position && !next) {
            scroll_.add_css_class("drop-area");
        } else {
            scroll_.remove_css_class("drop-area");
        }
    }

    Gtk::Widget& viewport_;
    Gtk::ScrolledWindow& scroll_;
    Gtk::ListBox& list_;
    bool allow_append_;
    std::function<bool(const Gtk::ListBoxRow&)> accept_row_;
    double x_ = 0;
    double y_ = 0;
    guint tick_ = 0;
    gint64 last_frame_ = 0;
    GWeakRef marked_row_;
    bool marked_after_ = false;
};

}  // namespace

void drop_on_list(Gtk::ScrolledWindow& scroll,
                  std::function<bool(const std::string&, const Gtk::ListBoxRow*, bool)> on_drop,
                  bool allow_append, std::function<bool(const Gtk::ListBoxRow&)> accept_row) {
    auto* viewport = dynamic_cast<Gtk::Viewport*>(scroll.get_child());
    auto* list = viewport ? dynamic_cast<Gtk::ListBox*>(viewport->get_child()) : nullptr;
    if (!list) {
        return;
    }
    auto state =
        std::make_shared<ListDrop>(*viewport, scroll, *list, allow_append, std::move(accept_row));
    auto target = Gtk::DropTarget::create(StrValue::value_type(),
                                          Gdk::DragAction::MOVE | Gdk::DragAction::COPY);
    const auto motion = sigc::track_obj([state](double x, double y) { return state->motion(x, y); },
                                        scroll, *viewport, *list);
    target->signal_enter().connect(motion, false);
    target->signal_motion().connect(motion, false);
    target->signal_leave().connect(sigc::track_obj([state] { state->stop(); }, scroll, *viewport));
    target->signal_drop().connect(sigc::track_obj(
                                      [state, on_drop = std::move(on_drop)](
                                          const Glib::ValueBase& value, double x, double y) {
                                          const auto position = state->locate(x, y);
                                          state->stop();
                                          if (!position || !G_VALUE_HOLDS_STRING(value.gobj())) {
                                              return false;
                                          }
                                          const char* payload = g_value_get_string(value.gobj());
                                          return on_drop(payload ? payload : "", position->row,
                                                         position->after);
                                      },
                                      scroll, *viewport, *list),
                                  false);
    viewport->signal_unmap().connect(sigc::track_obj([state] { state->stop(); }, scroll));
    viewport->add_controller(target);
}

long payload_num(const std::string& payload, const std::string& prefix) {
    if (payload.rfind(prefix, 0) != 0) {
        return -1;
    }
    return std::strtol(payload.c_str() + prefix.size(), nullptr, 10);
}

}  // namespace dp::ui
