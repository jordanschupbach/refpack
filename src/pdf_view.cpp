#include "pdf_view.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

namespace refpack {
namespace {
constexpr double page_gap = 14;
constexpr double line_step = 40;
}

PdfView::PdfView(GtkLabel* page_label)
    : widget_(gtk_grid_new()),
      canvas_(GTK_DRAWING_AREA(gtk_drawing_area_new())),
      scroll_(gtk_adjustment_new(0, 0, 0, line_step, 0, 0)),
      horizontal_(gtk_adjustment_new(0, 0, 0, line_step, 0, 0)),
      horizontal_bar_(gtk_scrollbar_new(GTK_ORIENTATION_HORIZONTAL, horizontal_)),
      page_label_(page_label) {
    gtk_widget_set_hexpand(canvas(), TRUE);
    gtk_widget_set_vexpand(canvas(), TRUE);
    gtk_widget_set_focusable(canvas(), TRUE);
    gtk_accessible_update_property(GTK_ACCESSIBLE(canvas()), GTK_ACCESSIBLE_PROPERTY_LABEL, "PDF document", -1);
    auto* grid = GTK_GRID(widget_);
    gtk_grid_attach(grid, canvas(), 0, 0, 1, 1);
    gtk_grid_attach(grid, gtk_scrollbar_new(GTK_ORIENTATION_VERTICAL, scroll_), 1, 0, 1, 1);
    gtk_grid_attach(grid, horizontal_bar_, 0, 1, 1, 1);
    gtk_widget_set_visible(horizontal_bar_, FALSE);
    gtk_drawing_area_set_draw_func(canvas_, +[](GtkDrawingArea*, cairo_t* cr, int, int, gpointer data) {
        static_cast<PdfView*>(data)->draw(cr);
    }, this, nullptr);
    g_signal_connect(canvas_, "resize", G_CALLBACK(+[](GtkDrawingArea*, int width, int height, gpointer data) {
        static_cast<PdfView*>(data)->layout(width, height);
    }), this);
    g_signal_connect(scroll_, "value-changed", G_CALLBACK(+[](GtkAdjustment*, gpointer data) {
        static_cast<PdfView*>(data)->update_scroll();
    }), this);
    g_signal_connect(horizontal_, "value-changed", G_CALLBACK(+[](GtkAdjustment*, gpointer data) {
        gtk_widget_queue_draw(static_cast<PdfView*>(data)->canvas());
    }), this);
    auto* wheel = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
    g_signal_connect(wheel, "scroll", G_CALLBACK(+[](GtkEventControllerScroll* controller, double dx, double dy,
                                                  gpointer data) -> gboolean {
        const double step = gtk_event_controller_scroll_get_unit(controller) == GDK_SCROLL_UNIT_WHEEL ? line_step : 1;
        const auto state = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(controller));
        if (dx == 0 && (state & GDK_SHIFT_MASK)) std::swap(dx, dy);
        static_cast<PdfView*>(data)->scroll_by(dy * step, dx * step);
        return TRUE;
    }), this);
    gtk_widget_add_controller(canvas(), wheel);
    auto* click = gtk_gesture_click_new();
    g_signal_connect(click, "pressed", G_CALLBACK(+[](GtkGestureClick* gesture, int, double, double, gpointer) {
        gtk_widget_grab_focus(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture)));
    }), nullptr);
    gtk_widget_add_controller(canvas(), GTK_EVENT_CONTROLLER(click));
}

void PdfView::set_document(PopplerDocument* document) {
    if (document) g_object_ref(document);
    document_.reset(document);
    pages_.clear();
    rendered_.clear();
    widest_ = 0;
    zoom_percent_ = 100;
    reset_keys();
    if (document_) {
        const int count = poppler_document_get_n_pages(document_.get());
        for (int index = 0; index < count; ++index) {
            std::unique_ptr<PopplerPage, decltype(&g_object_unref)> page(
                poppler_document_get_page(document_.get(), index), g_object_unref);
            double width = 0, height = 0;
            if (page) poppler_page_get_size(page.get(), &width, &height);
            if (!std::isfinite(width) || !std::isfinite(height) || width <= 0 || height <= 0) {
                width = 612;
                height = 792;
            }
            pages_.push_back({width, height});
            widest_ = std::max(widest_, width);
        }
    }
    layout(gtk_widget_get_width(canvas()), gtk_widget_get_height(canvas()), true);
}

int PdfView::page_at(double offset) const {
    const auto next = std::ranges::upper_bound(pages_, offset, {}, &Page::top);
    return std::max(0, static_cast<int>(next - pages_.begin()) - 1);
}

void PdfView::layout(int width, int height, bool reset) {
    double value = 0;
    double bottom = 0;
    if (has_pages()) {
        const double old_value = gtk_adjustment_get_value(scroll_);
        const int anchor = reset ? 0 : page_at(old_value);
        const double offset = (old_value - pages_[anchor].top) / scale_;
        const double fit = std::min(2.0, std::max(1.0, width - 2 * page_gap) / widest_);
        const double scale = fit * (zoom_percent_ / 100.0);
        if (scale != scale_) rendered_.clear();
        scale_ = scale;
        bottom = page_gap;
        for (auto& page : pages_) {
            page.top = bottom;
            bottom += page.height * scale_ + page_gap;
        }
        if (!reset && old_value > 0) value = pages_[anchor].top + offset * scale_;
    }
    gtk_adjustment_configure(scroll_, value, 0, std::max(bottom, static_cast<double>(height)),
                             line_step, height * 0.9, height);

    const double content_width = has_pages() ? widest_ * scale_ + 2 * page_gap : 0;
    const double upper = content_width > width + 0.5 ? content_width : width;
    const double old_upper = gtk_adjustment_get_upper(horizontal_);
    const double old_screen = gtk_adjustment_get_page_size(horizontal_);
    const double old_center = gtk_adjustment_get_value(horizontal_) + old_screen / 2;
    const double center = !reset && old_upper > 0 ? old_center / old_upper : 0.5;
    gtk_adjustment_configure(horizontal_, center * upper - width / 2.0, 0, upper, line_step, width * 0.9, width);
    gtk_widget_set_visible(horizontal_bar_, upper > width);
    update_scroll();
}

void PdfView::update_scroll() {
    gtk_widget_queue_draw(canvas());
    if (!has_pages()) {
        gtk_label_set_text(page_label_, "");
        return;
    }
    const double top = gtk_adjustment_get_value(scroll_);
    int first = page_at(top);
    const auto& page = pages_[first];
    if (first + 1 < static_cast<int>(pages_.size()) && page.top + page.height * scale_ <= top) ++first;
    const int last = std::max(first, page_at(top + gtk_adjustment_get_page_size(scroll_)));
    auto text = std::to_string(zoom_percent_) + "% · ";
    text += first == last ? "Page " + std::to_string(first + 1)
                          : "Pages " + std::to_string(first + 1) + "–" + std::to_string(last + 1);
    text += " of " + std::to_string(pages_.size());
    gtk_label_set_text(page_label_, text.c_str());
}

void PdfView::scroll_by(double distance, double sideways) {
    if (distance) gtk_adjustment_set_value(scroll_, gtk_adjustment_get_value(scroll_) + distance);
    if (sideways) gtk_adjustment_set_value(horizontal_, gtk_adjustment_get_value(horizontal_) + sideways);
}

bool PdfView::zoom_key(guint key, GdkModifierType modifiers) {
    if (!has_pages() || (modifiers != 0 && modifiers != GDK_SHIFT_MASK)) return false;
    const bool closer = key == GDK_KEY_plus || key == GDK_KEY_KP_Add;
    if (!closer && key != GDK_KEY_minus && key != GDK_KEY_KP_Subtract) return false;
    reset_keys();
    const int zoom = std::clamp(zoom_percent_ + (closer ? 25 : -25), 50, 400);
    if (zoom != std::exchange(zoom_percent_, zoom)) {
        layout(gtk_widget_get_width(canvas()), gtk_widget_get_height(canvas()));
    }
    return true;
}

bool PdfView::key_pressed(guint key, GdkModifierType modifiers) {
    const bool start = std::exchange(pending_g_, false) && key == GDK_KEY_g && modifiers == 0;
    const double screen = gtk_adjustment_get_page_size(scroll_);
    if (modifiers == GDK_CONTROL_MASK) {
        switch (key) {
        case GDK_KEY_d: scroll_by(screen / 2); return true;
        case GDK_KEY_u: scroll_by(-screen / 2); return true;
        case GDK_KEY_f: scroll_by(screen * 0.9); return true;
        case GDK_KEY_b: scroll_by(-screen * 0.9); return true;
        default: return false;
        }
    }
    if ((key == GDK_KEY_G && (modifiers == 0 || modifiers == GDK_SHIFT_MASK)) ||
        (modifiers == 0 && key == GDK_KEY_End)) {
        gtk_adjustment_set_value(scroll_, gtk_adjustment_get_upper(scroll_) - screen);
        return true;
    }
    if (modifiers != 0) return false;
    if (start || key == GDK_KEY_Home) {
        gtk_adjustment_set_value(scroll_, 0);
        return true;
    }
    switch (key) {
    case GDK_KEY_g: pending_g_ = true; return true;
    case GDK_KEY_h:
    case GDK_KEY_l:
        if (gtk_adjustment_get_upper(horizontal_) <= gtk_adjustment_get_page_size(horizontal_)) return false;
        scroll_by(0, key == GDK_KEY_h ? -line_step : line_step);
        return true;
    case GDK_KEY_j:
    case GDK_KEY_Down: scroll_by(line_step); return true;
    case GDK_KEY_k:
    case GDK_KEY_Up: scroll_by(-line_step); return true;
    case GDK_KEY_Page_Down: scroll_by(screen * 0.9); return true;
    case GDK_KEY_Page_Up: scroll_by(-screen * 0.9); return true;
    default: return false;
    }
}

PdfView::Surface PdfView::render(int index, const Page& size) const {
    std::unique_ptr<PopplerPage, decltype(&g_object_unref)> page(
        poppler_document_get_page(document_.get(), index), g_object_unref);
    if (!page) return Surface(nullptr, cairo_surface_destroy);
    const double raster_scale = std::min(scale_ * device_scale_, 3000.0 / std::max(size.width, size.height));
    Surface surface(cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                               static_cast<int>(std::ceil(size.width * raster_scale)),
                                               static_cast<int>(std::ceil(size.height * raster_scale))),
                    cairo_surface_destroy);
    if (cairo_surface_status(surface.get()) != CAIRO_STATUS_SUCCESS) return Surface(nullptr, cairo_surface_destroy);
    cairo_surface_set_device_scale(surface.get(), raster_scale, raster_scale);
    auto* cr = cairo_create(surface.get());
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_paint(cr);
    poppler_page_render(page.get(), cr);
    cairo_destroy(cr);
    return surface;
}

void PdfView::draw(cairo_t* cr) {
    cairo_set_source_rgb(cr, 0.24, 0.24, 0.24);
    cairo_paint(cr);
    if (!has_pages()) return;
    const int density = gtk_widget_get_scale_factor(canvas());
    if (density != std::exchange(device_scale_, density)) rendered_.clear();
    const double top = gtk_adjustment_get_value(scroll_);
    const double bottom = top + gtk_adjustment_get_page_size(scroll_);
    const int first = page_at(top);
    const int last = page_at(bottom);
    const double content_width = gtk_adjustment_get_upper(horizontal_);
    const double left = gtk_adjustment_get_value(horizontal_);
    // Keep page surfaces only for the viewport, even when the document is very long.
    std::erase_if(rendered_, [=](const auto& entry) { return entry.first < first || entry.first > last; });
    for (int index = first; index <= last; ++index) {
        const auto& page = pages_[index];
        const double x = (content_width - page.width * scale_) / 2 - left;
        auto cached = rendered_.find(index);
        if (cached == rendered_.end()) cached = rendered_.emplace(index, render(index, page)).first;
        cairo_save(cr);
        cairo_translate(cr, x, page.top - top);
        cairo_scale(cr, scale_, scale_);
        cairo_rectangle(cr, 0, 0, page.width, page.height);
        if (cached->second) {
            cairo_set_source_surface(cr, cached->second.get(), 0, 0);
            cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
            cairo_fill(cr);
        } else {
            cairo_set_source_rgb(cr, 1, 1, 1);
            cairo_fill(cr);
            cairo_set_source_rgb(cr, 0, 0, 0);
            cairo_move_to(cr, 20, 30);
            cairo_show_text(cr, "Cannot render this page.");
        }
        cairo_restore(cr);
    }
}

} // namespace refpack
