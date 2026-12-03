#include "keyboard_hints.hpp"

#include <pango/pangocairo.h>

#include <algorithm>
#include <deque>
#include <optional>
#include <string_view>
#include <utility>

namespace refpack {
namespace {

bool text_field(GtkWidget* widget) {
    return GTK_IS_EDITABLE(widget) || GTK_IS_TEXT_VIEW(widget);
}

bool target_control(GtkWidget* widget) {
    return text_field(widget) || GTK_IS_BUTTON(widget) || GTK_IS_MENU_BUTTON(widget) ||
           GTK_IS_CHECK_BUTTON(widget) ||
           (GTK_IS_LIST_BOX_ROW(widget) && gtk_list_box_row_get_activatable(GTK_LIST_BOX_ROW(widget))) ||
           (GTK_IS_DRAWING_AREA(widget) && gtk_widget_get_focusable(widget));
}

std::optional<graphene_rect_t> visible_bounds(GtkWidget* widget, GtkWidget* canvas) {
    if (!gtk_widget_get_mapped(widget) || !gtk_widget_is_sensitive(widget) ||
        gtk_widget_get_native(widget) != gtk_widget_get_native(canvas)) return std::nullopt;
    graphene_rect_t bounds, clip;
    graphene_rect_init(&clip, 0, 0, gtk_widget_get_width(canvas), gtk_widget_get_height(canvas));
    if (!gtk_widget_compute_bounds(widget, canvas, &bounds) ||
        !graphene_rect_intersection(&bounds, &clip, &bounds)) return std::nullopt;

    for (auto* parent = gtk_widget_get_parent(widget); parent && parent != gtk_widget_get_parent(canvas);
         parent = gtk_widget_get_parent(parent)) {
        if (gtk_widget_get_overflow(parent) != GTK_OVERFLOW_HIDDEN &&
            !GTK_IS_VIEWPORT(parent) && !GTK_IS_SCROLLED_WINDOW(parent)) continue;
        if (!gtk_widget_compute_bounds(parent, canvas, &clip) ||
            !graphene_rect_intersection(&bounds, &clip, &bounds)) return std::nullopt;
    }
    if (bounds.size.width < 8 || bounds.size.height < 8) return std::nullopt;
    return bounds;
}

std::deque<std::string> hint_codes(std::size_t count) {
    constexpr std::string_view letters = "abcdefghijklmnopqrstuvwxyz";
    std::deque<std::string> codes{""};
    // Expand whole branches so no displayed code is a prefix of another.
    while (codes.size() < count || codes.front().empty()) {
        auto prefix = std::move(codes.front());
        codes.pop_front();
        for (char letter : letters) codes.push_back(prefix + letter);
    }
    return codes;
}

} // namespace

KeyboardHints& KeyboardHints::attach(GtkWindow* window, KeyHandler keys, TextFocus text_focus) {
    auto* hints = new KeyboardHints(window, std::move(keys), std::move(text_focus));
    g_object_set_data_full(G_OBJECT(window), "refpack-keyboard-hints", hints,
                           +[](gpointer data) { delete static_cast<KeyboardHints*>(data); });
    return *hints;
}

KeyboardHints::KeyboardHints(GtkWindow* window, KeyHandler keys, TextFocus text_focus)
    : window_(window), keys_(std::move(keys)), text_focus_(std::move(text_focus)) {
    connect_events(GTK_WIDGET(window_));
    g_signal_connect(window_, "notify::focus-widget", G_CALLBACK(+[](GObject*, GParamSpec*, gpointer data) {
        static_cast<KeyboardHints*>(data)->cancel();
    }), this);
    g_signal_connect(window_, "notify::is-active", G_CALLBACK(+[](GtkWindow* window, GParamSpec*, gpointer data) {
        if (!gtk_window_is_active(window)) static_cast<KeyboardHints*>(data)->cancel();
    }), this);
}

void KeyboardHints::connect_events(GtkWidget* host) {
    auto* controller = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(controller, GTK_PHASE_CAPTURE);
    g_signal_connect(controller, "key-pressed",
        G_CALLBACK(+[](GtkEventControllerKey* controller, guint key, guint, GdkModifierType state,
                       gpointer data) -> gboolean {
            auto* event = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(controller));
            if (event && gdk_key_event_is_modifier(event)) return FALSE;
            auto& hints = *static_cast<KeyboardHints*>(data);
            auto* host = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(controller));
            if (GTK_IS_WINDOW(host)) {
                auto* focus = gtk_window_get_focus(hints.window_);
                if (focus && GTK_IS_POPOVER(gtk_widget_get_native(focus))) return FALSE;
            }
            return hints.key_pressed(key, state, gtk_widget_get_native(host));
        }), this);
    gtk_widget_add_controller(host, controller);
    auto* click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click), GTK_PHASE_CAPTURE);
    g_signal_connect(click, "pressed", G_CALLBACK(+[](GtkGestureClick*, int, double, double, gpointer data) {
        static_cast<KeyboardHints*>(data)->cancel();
    }), this);
    gtk_widget_add_controller(host, GTK_EVENT_CONTROLLER(click));
    auto* wheel = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
    gtk_event_controller_set_propagation_phase(wheel, GTK_PHASE_CAPTURE);
    g_signal_connect(wheel, "scroll", G_CALLBACK(+[](GtkEventControllerScroll*, double, double,
                                                   gpointer data) -> gboolean {
        static_cast<KeyboardHints*>(data)->cancel();
        return FALSE;
    }), this);
    gtk_widget_add_controller(host, wheel);
}

GtkWidget* KeyboardHints::overlay(GtkWidget* content, GtkPopover* popover) {
    auto* overlay = GTK_OVERLAY(gtk_overlay_new());
    auto* canvas = gtk_drawing_area_new();
    gtk_widget_set_can_target(canvas, FALSE);
    gtk_accessible_update_state(GTK_ACCESSIBLE(canvas), GTK_ACCESSIBLE_STATE_HIDDEN, TRUE, -1);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(canvas),
        +[](GtkDrawingArea* area, cairo_t* cr, int width, int height, gpointer data) {
            static_cast<KeyboardHints*>(data)->draw(GTK_WIDGET(area), cr, width, height);
        }, this, nullptr);
    gtk_overlay_set_child(overlay, content);
    gtk_overlay_add_overlay(overlay, canvas);
    layers_.push_back({content, WidgetRef(GTK_WIDGET(g_object_ref(canvas)), g_object_unref)});
    if (popover) {
        connect_events(GTK_WIDGET(popover));
        g_signal_connect(popover, "closed", G_CALLBACK(+[](GtkPopover*, gpointer data) {
            static_cast<KeyboardHints*>(data)->cancel();
        }), this);
    }
    return GTK_WIDGET(overlay);
}

bool KeyboardHints::key_pressed(guint key, GdkModifierType state, GtkNative* surface) {
    const auto modifiers = state & gtk_accelerator_get_default_mod_mask();
    if (modifiers == GDK_ALT_MASK && key == GDK_KEY_f) {
        if (targets_.empty()) show(surface);
        else cancel();
        return true;
    }
    if (targets_.empty()) return keys_ && keys_(key, state, surface != GTK_NATIVE(window_));
    if (key == GDK_KEY_Escape) {
        cancel();
        return true;
    }
    if (modifiers != 0 && modifiers != GDK_SHIFT_MASK) return true;
    if (key == GDK_KEY_BackSpace) {
        if (!prefix_.empty()) prefix_.pop_back();
        redraw();
        return true;
    }
    const auto letter = gdk_keyval_to_lower(key);
    if (letter < GDK_KEY_a || letter > GDK_KEY_z) return true;
    prefix_ += static_cast<char>(letter);
    auto match = std::ranges::find_if(targets_, [this](const Target& target) {
        return target.code.starts_with(prefix_) && visible_bounds(target.widget.get(), target.canvas);
    });
    if (match == targets_.end()) {
        prefix_.pop_back();
        gtk_widget_error_bell(GTK_WIDGET(window_));
    } else if (match->code == prefix_) {
        auto widget = std::move(match->widget);
        cancel();
        activate(widget.get());
    } else {
        redraw();
    }
    return true;
}

void KeyboardHints::show(GtkNative* surface) {
    for (auto& layer : layers_) {
        if (!gtk_widget_get_mapped(layer.canvas.get()) || gtk_widget_get_native(layer.canvas.get()) != surface) continue;
        const auto before = targets_.size();
        collect(layer.content, layer.canvas.get());
        layer.active = targets_.size() > before;
    }
    if (targets_.empty()) return;
    auto codes = hint_codes(targets_.size());
    for (auto& target : targets_) {
        target.code = std::move(codes.front());
        codes.pop_front();
    }
    redraw();
}

void KeyboardHints::cancel() {
    if (targets_.empty()) return;
    std::vector<Target> previous;
    previous.swap(targets_);
    prefix_.clear();
    redraw();
    for (auto& layer : layers_) layer.active = false;
}

void KeyboardHints::collect(GtkWidget* widget, GtkWidget* canvas) {
    if (!visible_bounds(widget, canvas)) return;
    if (target_control(widget)) {
        targets_.push_back({WidgetRef(GTK_WIDGET(g_object_ref(widget)), g_object_unref), canvas, {}});
        return;
    }
    for (auto* child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child)) {
        collect(child, canvas);
    }
}

void KeyboardHints::redraw() const {
    for (const auto& layer : layers_) {
        if (layer.active) gtk_widget_queue_draw(layer.canvas.get());
    }
}

void KeyboardHints::draw(GtkWidget* canvas, cairo_t* cr, int width, int height) const {
    if (targets_.empty()) return;
    std::unique_ptr<PangoLayout, decltype(&g_object_unref)> layout(
        gtk_widget_create_pango_layout(canvas, nullptr), g_object_unref);
    const auto* inherited = pango_context_get_font_description(pango_layout_get_context(layout.get()));
    auto* font = pango_font_description_copy(inherited);
    pango_font_description_set_family(font, "Monospace");
    pango_font_description_set_weight(font, PANGO_WEIGHT_BOLD);
    pango_layout_set_font_description(layout.get(), font);
    pango_font_description_free(font);
    for (const auto& target : targets_) {
        if (target.canvas != canvas || !target.code.starts_with(prefix_)) continue;
        const auto bounds = visible_bounds(target.widget.get(), canvas);
        if (!bounds) continue;
        pango_layout_set_text(layout.get(), target.code.c_str(), -1);
        int text_width, text_height;
        pango_layout_get_pixel_size(layout.get(), &text_width, &text_height);
        const int badge_width = text_width + 10;
        const int badge_height = text_height + 4;
        const auto& origin = bounds->origin;
        const double x = std::clamp<double>(origin.x + 2, 1, std::max(1, width - badge_width - 1));
        const double y = std::clamp<double>(origin.y + 1, 1, std::max(1, height - badge_height - 1));
        cairo_rectangle(cr, x + 0.5, y + 0.5, badge_width - 1, badge_height - 1);
        cairo_set_source_rgb(cr, 1, 0.87, 0.39);
        cairo_fill_preserve(cr);
        cairo_set_line_width(cr, 1);
        cairo_set_source_rgb(cr, 0.28, 0.19, 0.06);
        cairo_stroke(cr);
        cairo_move_to(cr, x + 5, y + 2);
        cairo_set_source_rgb(cr, 0.12, 0.08, 0.02);
        pango_cairo_show_layout(cr, layout.get());
    }
}

void KeyboardHints::activate(GtkWidget* widget) const {
    const bool focused = gtk_widget_grab_focus(widget);
    if (text_field(widget)) {
        if (focused && text_focus_) text_focus_();
    } else if (GTK_IS_MENU_BUTTON(widget)) {
        gtk_menu_button_popup(GTK_MENU_BUTTON(widget));
    } else if (!GTK_IS_DRAWING_AREA(widget)) {
        gtk_widget_activate(widget);
    }
}

} // namespace refpack
