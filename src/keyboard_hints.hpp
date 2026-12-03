#pragma once

#include <gtk/gtk.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace refpack {

class KeyboardHints {
public:
    using KeyHandler = std::function<bool(guint, GdkModifierType, bool in_menu)>;
    using TextFocus = std::function<void()>;

    static KeyboardHints& attach(GtkWindow* window, KeyHandler keys = {}, TextFocus text_focus = {});
    GtkWidget* overlay(GtkWidget* content, GtkPopover* popover = nullptr);
    void cancel();

private:
    using WidgetRef = std::unique_ptr<GtkWidget, decltype(&g_object_unref)>;
    struct Layer {
        GtkWidget* content;
        WidgetRef canvas;
        bool active = false;
    };

    struct Target {
        WidgetRef widget;
        GtkWidget* canvas;
        std::string code;
    };

    KeyboardHints(GtkWindow* window, KeyHandler keys, TextFocus text_focus);
    GtkWindow* window_;
    KeyHandler keys_;
    TextFocus text_focus_;
    std::vector<Layer> layers_;
    std::vector<Target> targets_;
    std::string prefix_;

    void connect_events(GtkWidget* host);
    bool key_pressed(guint key, GdkModifierType state, GtkNative* surface);
    void show(GtkNative* surface);
    void collect(GtkWidget* widget, GtkWidget* canvas);
    void redraw() const;
    void draw(GtkWidget* canvas, cairo_t* cr, int width, int height) const;
    void activate(GtkWidget* widget) const;
};

} // namespace refpack
