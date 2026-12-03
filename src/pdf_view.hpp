#pragma once

#include <gtk/gtk.h>
#include <poppler.h>

#include <map>
#include <memory>
#include <vector>

namespace refpack {

class PdfView {
public:
    explicit PdfView(GtkLabel* page_label);
    PdfView(const PdfView&) = delete;
    PdfView& operator=(const PdfView&) = delete;

    GtkWidget* widget() const { return widget_; }
    GtkWidget* canvas() const { return GTK_WIDGET(canvas_); }
    bool has_pages() const { return !pages_.empty(); }
    void set_document(PopplerDocument* document);
    void reset_keys() { pending_g_ = false; }
    bool zoom_key(guint key, GdkModifierType modifiers);
    bool key_pressed(guint key, GdkModifierType modifiers);

private:
    struct Page {
        double width;
        double height;
        double top = 0;
    };
    using Surface = std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)>;

    GtkWidget* widget_;
    GtkDrawingArea* canvas_;
    GtkAdjustment* scroll_;
    GtkAdjustment* horizontal_;
    GtkWidget* horizontal_bar_;
    GtkLabel* page_label_;
    std::unique_ptr<PopplerDocument, decltype(&g_object_unref)> document_{nullptr, g_object_unref};
    std::vector<Page> pages_;
    std::map<int, Surface> rendered_;
    double widest_ = 0;
    double scale_ = 1;
    int zoom_percent_ = 100;
    int device_scale_ = 0;
    bool pending_g_ = false;

    int page_at(double offset) const;
    void layout(int width, int height, bool reset = false);
    void update_scroll();
    void scroll_by(double distance, double sideways = 0);
    void draw(cairo_t* cr);
    Surface render(int index, const Page& page) const;
};

} // namespace refpack
