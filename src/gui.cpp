#include "download.hpp"
#include "formats.hpp"
#include "keyboard_hints.hpp"
#include "pdf_view.hpp"

#include <gtk/gtk.h>

#include <algorithm>
#include <array>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace {
using namespace refpack;

struct EditorField {
    const char* name;
    const char* label;
    bool wide = false;
    int height = 36;
};

constexpr std::array editor_fields = {
    EditorField{"title", "Title", true},
    EditorField{"author", "Author"},
    EditorField{"year", "Year"},
    EditorField{"journal", "Journal"},
    EditorField{"publisher", "Publisher"},
    EditorField{"doi", "DOI"},
    EditorField{"url", "URL"},
    EditorField{"file", "Attachment path", true},
    EditorField{"note", "Notes", true, 74},
};

struct ExportFormat {
    Format format;
    const char* name;
    const char* extension;
};

constexpr std::array export_formats = {
    ExportFormat{Format::bibtex, "BibTeX", ".bib"},
    ExportFormat{Format::mepml, "MEPML", ".mepml"},
    ExportFormat{Format::csv, "CSV", ".csv"},
};

bool listed_field(std::string_view name) {
    return std::ranges::any_of(editor_fields, [name](const EditorField& field) {
        return name == field.name;
    });
}

std::string serialize_additional(const Reference& reference) {
    std::string result;
    for (const auto& [name, value] : reference.fields) {
        if (listed_field(name)) continue;
        result += name + " = ";
        for (char c : value) {
            result += c;
            if (c == '\n') result += "  ";
        }
        result += '\n';
    }
    return result;
}

void parse_additional(Reference& reference, std::string_view text) {
    std::istringstream input{std::string(text)};
    Fields fields;
    std::string* value = nullptr;
    for (std::string line; std::getline(input, line);) {
        if (line.starts_with("  ") && value) {
            *value += '\n' + line.substr(2);
            continue;
        }
        if (trim(line).empty()) continue;
        const auto equal = line.find('=');
        if (equal == line.npos) throw std::runtime_error("Additional fields use name = value.");
        auto name = lower(trim(std::string_view(line).substr(0, equal)));
        if (!valid_name(name) || listed_field(name) || fields.contains(name)) {
            throw std::runtime_error("Invalid or duplicate additional field: " + name);
        }
        auto contents = line.substr(equal + 1);
        if (contents.starts_with(' ')) contents.erase(0, 1);
        value = &fields.emplace(std::move(name), std::move(contents)).first->second;
    }
    for (auto& [name, contents] : fields) reference.set(name, std::move(contents));
}

std::string title(const Reference& reference) {
    auto value = display_text(reference.field("title"));
    return value.empty() ? "Untitled reference" : value;
}

void margins(GtkWidget* widget, int amount) {
    gtk_widget_set_margin_top(widget, amount);
    gtk_widget_set_margin_bottom(widget, amount);
    gtk_widget_set_margin_start(widget, amount);
    gtk_widget_set_margin_end(widget, amount);
}

GtkWidget* label(const char* text, const char* style = nullptr) {
    auto* widget = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(widget), 0);
    if (style) gtk_widget_add_css_class(widget, style);
    return widget;
}

void ellipsize(GtkWidget* widget, int width, PangoEllipsizeMode mode = PANGO_ELLIPSIZE_END) {
    gtk_label_set_ellipsize(GTK_LABEL(widget), mode);
    gtk_label_set_max_width_chars(GTK_LABEL(widget), width);
}

void accessible_name(GtkWidget* widget, const char* name) {
    gtk_accessible_update_property(GTK_ACCESSIBLE(widget), GTK_ACCESSIBLE_PROPERTY_LABEL, name, -1);
}

void load_styles(GtkCssProvider* provider, const char* styles) {
#if GTK_CHECK_VERSION(4, 12, 0)
    gtk_css_provider_load_from_string(provider, styles);
#else
    gtk_css_provider_load_from_data(provider, styles, -1);
#endif
}

void install_focus_styles(GdkDisplay* display) {
    constexpr auto styles = R"css(
        .refpack-pane {
            border: 2px solid transparent;
        }
        .refpack-pane:focus-within {
            border-color: @theme_selected_bg_color;
        }
        .refpack-pane row:focus-within,
        .refpack-pane entry:focus-within,
        .refpack-pane searchentry:focus-within,
        .refpack-pane button:focus,
        .refpack-pane drawingarea:focus,
        .refpack-pane scrollbar:focus-within,
        .refpack-pane .refpack-field:focus-within,
        .refpack-pane .refpack-preview:focus {
            outline: 2px solid @theme_selected_bg_color;
            outline-offset: -2px;
        }
        .refpack-pane row:selected:focus-within {
            outline-color: @theme_selected_fg_color;
        }
    )css";
    auto* provider = gtk_css_provider_new();
    load_styles(provider, styles);
    gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(provider),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(provider);
}

GtkWidget* pane_frame(GtkWidget* child) {
    auto* frame = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(frame, "refpack-pane");
    gtk_widget_set_vexpand(child, TRUE);
    gtk_box_append(GTK_BOX(frame), child);
    return frame;
}

GtkWidget* scroll(GtkWidget* child, bool frame = false) {
    auto* widget = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(widget), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_has_frame(GTK_SCROLLED_WINDOW(widget), frame);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(widget), child);
    return widget;
}

GtkTextBuffer* text_buffer(GtkWidget* widget) {
    return gtk_text_view_get_buffer(GTK_TEXT_VIEW(widget));
}

enum class TextMotion {
    previous_character, next_character, next_word, previous_word, word_end, line_start, first_nonblank, line_end
};
enum class WordPart { end, empty_line, space, keyword, punctuation };

WordPart word_part(const GtkTextIter& position, bool whole_word) {
    if (gtk_text_iter_is_end(&position)) return WordPart::end;
    if (gtk_text_iter_starts_line(&position) && gtk_text_iter_ends_line(&position)) {
        return WordPart::empty_line;
    }
    const auto character = gtk_text_iter_get_char(&position);
    if (g_unichar_isspace(character)) return WordPart::space;
    if (whole_word || character == '_' || g_unichar_isalnum(character)) return WordPart::keyword;
    return WordPart::punctuation;
}

bool is_word(WordPart part) {
    return part == WordPart::keyword || part == WordPart::punctuation;
}

void move_text_iter(GtkTextIter& position, TextMotion motion, bool whole_word) {
    const auto part = [whole_word](const GtkTextIter& iter) { return word_part(iter, whole_word); };
    switch (motion) {
    case TextMotion::previous_character:
        if (!gtk_text_iter_starts_line(&position)) gtk_text_iter_backward_cursor_position(&position);
        return;
    case TextMotion::next_character:
        if (!gtk_text_iter_ends_line(&position)) gtk_text_iter_forward_cursor_position(&position);
        return;
    case TextMotion::next_word: {
        const auto start = part(position);
        gtk_text_iter_forward_cursor_position(&position);
        if (is_word(start)) {
            while (part(position) == start) gtk_text_iter_forward_cursor_position(&position);
        }
        while (part(position) == WordPart::space) gtk_text_iter_forward_cursor_position(&position);
        break;
    }
    case TextMotion::previous_word: {
        if (!gtk_text_iter_backward_cursor_position(&position)) break;
        while (part(position) == WordPart::space && gtk_text_iter_backward_cursor_position(&position)) {}
        const auto start = part(position);
        auto previous = position;
        while (is_word(start) && gtk_text_iter_backward_cursor_position(&previous) && part(previous) == start) {
            position = previous;
        }
        break;
    }
    case TextMotion::word_end: {
        gtk_text_iter_forward_cursor_position(&position);
        while (part(position) == WordPart::space || part(position) == WordPart::empty_line) {
            gtk_text_iter_forward_cursor_position(&position);
        }
        const auto start = part(position);
        auto next = position;
        while (is_word(start) && gtk_text_iter_forward_cursor_position(&next) && part(next) == start) {
            position = next;
        }
        break;
    }
    case TextMotion::line_start:
        gtk_text_iter_set_line_offset(&position, 0);
        return;
    case TextMotion::first_nonblank:
        gtk_text_iter_set_line_offset(&position, 0);
        while (!gtk_text_iter_ends_line(&position) && part(position) == WordPart::space) {
            gtk_text_iter_forward_cursor_position(&position);
        }
        break;
    case TextMotion::line_end:
        if (!gtk_text_iter_ends_line(&position)) gtk_text_iter_forward_to_line_end(&position);
        break;
    }
}

void clamp_normal_cursor(GtkTextIter& position) {
    if (gtk_text_iter_ends_line(&position) && !gtk_text_iter_starts_line(&position)) {
        gtk_text_iter_backward_cursor_position(&position);
    }
}

struct CursorMotion {
    TextMotion motion;
    bool whole_word = false;
};

std::optional<CursorMotion> cursor_motion(guint key) {
    switch (key) {
    case GDK_KEY_h: return CursorMotion{TextMotion::previous_character};
    case GDK_KEY_l: return CursorMotion{TextMotion::next_character};
    case GDK_KEY_w: return CursorMotion{TextMotion::next_word};
    case GDK_KEY_W: return CursorMotion{TextMotion::next_word, true};
    case GDK_KEY_b: return CursorMotion{TextMotion::previous_word};
    case GDK_KEY_B: return CursorMotion{TextMotion::previous_word, true};
    case GDK_KEY_e: return CursorMotion{TextMotion::word_end};
    case GDK_KEY_E: return CursorMotion{TextMotion::word_end, true};
    case GDK_KEY_0: return CursorMotion{TextMotion::line_start};
    case GDK_KEY_asciicircum: return CursorMotion{TextMotion::first_nonblank};
    case GDK_KEY_dollar: return CursorMotion{TextMotion::line_end};
    default: return std::nullopt;
    }
}

class TextInput {
public:
    explicit TextInput(GtkWidget* widget) : widget_(widget) {
        if (GTK_IS_TEXT_VIEW(widget_)) {
            buffer_ = text_buffer(widget_);
        } else {
            // Use GTK's grapheme boundaries for single-line fields as well.
            entry_buffer_.reset(gtk_text_buffer_new(nullptr));
            buffer_ = entry_buffer_.get();
            gtk_text_buffer_set_text(buffer_, gtk_editable_get_text(GTK_EDITABLE(widget_)), -1);
        }
    }

    GtkTextIter cursor() const {
        GtkTextIter position;
        if (entry_buffer_) {
            gtk_text_buffer_get_iter_at_offset(buffer_, &position, gtk_editable_get_position(GTK_EDITABLE(widget_)));
        } else {
            gtk_text_buffer_get_iter_at_mark(buffer_, &position, gtk_text_buffer_get_insert(buffer_));
        }
        return position;
    }

    void place_cursor(const GtkTextIter& position) const {
        if (entry_buffer_) {
            gtk_editable_set_position(GTK_EDITABLE(widget_), gtk_text_iter_get_offset(&position));
        } else {
            gtk_text_buffer_place_cursor(buffer_, &position);
            gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(widget_), gtk_text_buffer_get_insert(buffer_));
        }
    }

    void erase(GtkTextIter first, GtkTextIter last, bool changing) const {
        gtk_text_iter_order(&first, &last);
        if (!gtk_text_iter_equal(&first, &last)) {
            if (entry_buffer_) {
                gtk_editable_delete_text(GTK_EDITABLE(widget_), gtk_text_iter_get_offset(&first), gtk_text_iter_get_offset(&last));
                gtk_text_buffer_delete(buffer_, &first, &last);
            } else {
                gtk_text_buffer_begin_user_action(buffer_);
                gtk_text_buffer_delete(buffer_, &first, &last);
                gtk_text_buffer_end_user_action(buffer_);
            }
        }
        if (!changing) clamp_normal_cursor(first);
        place_cursor(first);
    }

private:
    GtkWidget* widget_;
    GtkTextBuffer* buffer_;
    std::unique_ptr<GtkTextBuffer, decltype(&g_object_unref)> entry_buffer_{nullptr, g_object_unref};
};

enum class TextOperator { change, erase };
enum class WordObject { inner, around };

void advance_over(GtkTextIter& position, WordPart part, bool whole_word) {
    while (!gtk_text_iter_ends_line(&position) && word_part(position, whole_word) == part) {
        gtk_text_iter_forward_cursor_position(&position);
    }
}

void retreat_over(GtkTextIter& position, WordPart part, bool whole_word) {
    auto previous = position;
    while (!gtk_text_iter_starts_line(&position) && gtk_text_iter_backward_cursor_position(&previous) &&
           word_part(previous, whole_word) == part) {
        position = previous;
    }
}

void edit_word(const TextInput& input, TextOperator operation, WordObject object, bool whole_word) {
    auto first = input.cursor();
    clamp_normal_cursor(first);
    auto last = first;
    if (!gtk_text_iter_ends_line(&first)) {
        const auto part = word_part(first, whole_word);
        retreat_over(first, part, whole_word);
        advance_over(last, part, whole_word);
        if (object == WordObject::around) {
            if (part == WordPart::space && !gtk_text_iter_ends_line(&last)) {
                advance_over(last, word_part(last, whole_word), whole_word);
            } else if (!gtk_text_iter_ends_line(&last) && word_part(last, whole_word) == WordPart::space) {
                advance_over(last, WordPart::space, whole_word);
            } else if (is_word(part)) {
                retreat_over(first, WordPart::space, whole_word);
            }
        }
    }
    input.erase(first, last, operation == TextOperator::change);
}

void edit_motion(const TextInput& input, TextOperator operation, CursorMotion motion) {
    auto first = input.cursor();
    clamp_normal_cursor(first);
    auto last = first;
    const bool changing = operation == TextOperator::change;
    const auto part = word_part(first, motion.whole_word);
    if (motion.motion == TextMotion::next_word && changing && is_word(part)) {
        // cw changes the rest of the current word and keeps the following spaces.
        advance_over(last, part, motion.whole_word);
    } else if (motion.motion == TextMotion::next_word && gtk_text_iter_ends_line(&first)) {
        if (!changing && part == WordPart::empty_line) gtk_text_iter_forward_cursor_position(&last);
    } else {
        move_text_iter(last, motion.motion, motion.whole_word);
        if (motion.motion == TextMotion::word_end && !gtk_text_iter_ends_line(&last)) {
            gtk_text_iter_forward_cursor_position(&last);
        }
        if (motion.motion == TextMotion::next_word && gtk_text_iter_get_line(&last) != gtk_text_iter_get_line(&first)) {
            last = first;
            gtk_text_iter_forward_to_line_end(&last);
        }
    }
    input.erase(first, last, changing);
}

void edit_line(const TextInput& input, TextOperator operation) {
    auto first = input.cursor();
    gtk_text_iter_set_line_offset(&first, 0);
    auto last = first;
    if (!gtk_text_iter_ends_line(&last)) gtk_text_iter_forward_to_line_end(&last);
    if (operation == TextOperator::erase) {
        if (!gtk_text_iter_is_end(&last)) gtk_text_iter_forward_cursor_position(&last);
        else if (!gtk_text_iter_is_start(&first)) gtk_text_iter_backward_cursor_position(&first);
    }
    input.erase(first, last, operation == TextOperator::change);
}

std::string contents(GtkWidget* text_view) {
    GtkTextIter first, last;
    auto* buffer = text_buffer(text_view);
    gtk_text_buffer_get_bounds(buffer, &first, &last);
    std::unique_ptr<char, decltype(&g_free)> text(gtk_text_buffer_get_text(buffer, &first, &last, FALSE), g_free);
    return text.get();
}

void set_contents(GtkWidget* text_view, std::string_view text) {
    gtk_text_buffer_set_text(text_buffer(text_view), text.empty() ? "" : text.data(), static_cast<int>(text.size()));
}

GtkWidget* text_input(const char* name) {
    auto* widget = gtk_text_view_new();
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(widget), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_accepts_tab(GTK_TEXT_VIEW(widget), FALSE);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(widget), 8);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(widget), 8);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(widget), 6);
    gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(widget), 6);
    accessible_name(widget, name);
    return widget;
}

void alert(GtkWindow* parent, const char* title, const char* detail) {
    auto* dialog = gtk_alert_dialog_new("%s", title);
    gtk_alert_dialog_set_detail(dialog, detail);
    gtk_alert_dialog_show(dialog, parent);
    g_object_unref(dialog);
}

struct FileAction {
    GtkWindow* parent;
    std::function<void(const fs::path&)> apply;
    bool saving;
};

void finish_file(GObject* source, GAsyncResult* result, gpointer data) {
    std::unique_ptr<FileAction> action(static_cast<FileAction*>(data));
    auto* dialog = GTK_FILE_DIALOG(source);
    GError* error = nullptr;
    auto* selected = action->saving ? gtk_file_dialog_save_finish(dialog, result, &error)
                                    : gtk_file_dialog_open_finish(dialog, result, &error);
    const bool parent_open = gtk_widget_get_realized(GTK_WIDGET(action->parent));
    if (selected) {
        std::unique_ptr<GFile, decltype(&g_object_unref)> file(selected, g_object_unref);
        if (parent_open) {
            try {
                const auto* path = g_file_peek_path(file.get());
                if (!path) throw std::runtime_error("Choose a file on the local filesystem.");
                action->apply(fs::path(path));
            } catch (const std::exception& exception) {
                alert(action->parent, "File operation failed", exception.what());
            }
        }
    } else if (error) {
        if (parent_open && !g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED)
            && !g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_CANCELLED)) {
            alert(action->parent, "File chooser failed", error->message);
        }
        g_error_free(error);
    }
    g_object_unref(action->parent);
}

void choose_file(GtkWindow* parent, const char* title, std::function<void(const fs::path&)> apply,
                 const char* suggested_name = nullptr) {
    auto* dialog = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dialog, title);
    auto* action = new FileAction{GTK_WINDOW(g_object_ref(parent)), std::move(apply), suggested_name != nullptr};
    if (suggested_name) {
        gtk_file_dialog_set_initial_name(dialog, suggested_name);
        gtk_file_dialog_save(dialog, parent, nullptr, finish_file, action);
    } else {
        gtk_file_dialog_open(dialog, parent, nullptr, finish_file, action);
    }
    g_object_unref(dialog);
}

class Desktop {
public:
    explicit Desktop(Library library) : library_(std::move(library)) {
        g_weak_ref_init(&library_focus_, nullptr);
        g_weak_ref_init(&main_focus_, nullptr);
    }
    Desktop(const Desktop&) = delete;
    Desktop& operator=(const Desktop&) = delete;
    ~Desktop() {
        g_weak_ref_clear(&library_focus_);
        g_weak_ref_clear(&main_focus_);
    }

    void activate(GtkApplication* application) {
        if (window_) {
            gtk_window_present(window_);
            return;
        }
        window_ = GTK_WINDOW(gtk_application_window_new(application));
        hints_ = &KeyboardHints::attach(window_,
            [this](guint key, GdkModifierType state, bool in_menu) {
                return in_menu ? ui_size_key(key, state) : key_pressed(key, state);
            },
            [this] { set_mode(Mode::insert); });
        auto* display = gtk_widget_get_display(GTK_WIDGET(window_));
        install_focus_styles(display);
        size_styles_.reset(gtk_css_provider_new());
        gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(size_styles_.get()),
                                                    GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        gtk_window_set_title(window_, "Refpack");
        gtk_window_set_icon_name(window_, "accessories-dictionary");
        gtk_window_set_default_size(window_, 1080, 740);
        g_signal_connect(window_, "close-request", G_CALLBACK(+[](GtkWindow*, gpointer data) -> gboolean {
            auto& app = *static_cast<Desktop*>(data);
            if (!app.dirty_) return FALSE;
            app.after_discard([&app] { gtk_window_destroy(app.window_); });
            return TRUE;
        }), this);

        auto* header = gtk_header_bar_new();
        auto* brand = label("Refpack", "title");
        gtk_header_bar_set_title_widget(GTK_HEADER_BAR(header), brand);
        auto* refresh = gtk_button_new_from_icon_name("view-refresh-symbolic");
        gtk_widget_set_tooltip_text(refresh, "Refresh library");
        accessible_name(refresh, "Refresh library");
        connect<&Desktop::refresh>(refresh);
        gtk_header_bar_pack_start(GTK_HEADER_BAR(header), refresh);
        auto* add = button<&Desktop::new_reference>("New Reference");
        gtk_widget_add_css_class(add, "suggested-action");
        gtk_header_bar_pack_end(GTK_HEADER_BAR(header), add);
        gtk_header_bar_pack_end(GTK_HEADER_BAR(header), button<&Desktop::open_import>("Import…"));
        gtk_window_set_titlebar(window_, hints_->overlay(header));

        auto* root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        library_split_ = GTK_PANED(gtk_paned_new(GTK_ORIENTATION_HORIZONTAL));
        gtk_widget_set_vexpand(GTK_WIDGET(library_split_), TRUE);
        sidebar_ = make_sidebar();
        gtk_paned_set_start_child(library_split_, pane_frame(sidebar_));
        reference_split_ = GTK_PANED(gtk_paned_new(GTK_ORIENTATION_HORIZONTAL));
        gtk_paned_set_start_child(reference_split_, pane_frame(make_editor()));
        preview_ = pane_frame(make_preview());
        gtk_widget_set_visible(preview_, FALSE);
        gtk_paned_set_end_child(reference_split_, preview_);
        gtk_paned_set_resize_start_child(reference_split_, TRUE);
        gtk_paned_set_resize_end_child(reference_split_, TRUE);
        gtk_paned_set_shrink_start_child(reference_split_, FALSE);
        gtk_paned_set_shrink_end_child(reference_split_, FALSE);
        gtk_paned_set_wide_handle(reference_split_, TRUE);
        gtk_paned_set_end_child(library_split_, GTK_WIDGET(reference_split_));
        gtk_paned_set_resize_start_child(library_split_, FALSE);
        gtk_paned_set_shrink_start_child(library_split_, FALSE);
        gtk_paned_set_shrink_end_child(library_split_, FALSE);
        gtk_paned_set_wide_handle(library_split_, TRUE);
        gtk_paned_set_position(library_split_, 330);
        gtk_box_append(GTK_BOX(root), GTK_WIDGET(library_split_));

        auto* footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        margins(footer, 10);
        const auto path = path_text(library_.path());
        auto* location = label(path.c_str(), "dim-label");
        gtk_widget_set_hexpand(location, TRUE);
        gtk_widget_set_tooltip_text(location, path.c_str());
        ellipsize(location, 46, PANGO_ELLIPSIZE_MIDDLE);
        status_ = GTK_LABEL(label("", "dim-label"));
        keyboard_status_ = GTK_LABEL(label("", "heading"));
        gtk_widget_set_tooltip_text(GTK_WIDGET(keyboard_status_),
            "Navigation: h j k l to move focus, e to edit, i to insert\n"
            "Field Normal: h j k l, w b e and 0 ^ $ to move the cursor\n"
            "Esc: Insert → Normal → Navigation\n"
            "ciw / cw: Change word   diw / dw: Delete word\n"
            "Alt+h / Alt+l: Switch pane   /: Search\n"
            "Alt+Shift+h/j/k/l: Resize pane\n"
            "Alt+f: Show hints for visible controls\n"
            "Ctrl++ / Ctrl+_: Increase / decrease interface size\n"
            "p: Open PDF   n: New reference   Ctrl+S: Save");
        gtk_box_append(GTK_BOX(footer), location);
        gtk_box_append(GTK_BOX(footer), GTK_WIDGET(status_));
        gtk_box_append(GTK_BOX(footer), GTK_WIDGET(keyboard_status_));
        gtk_box_append(GTK_BOX(root), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
        gtk_box_append(GTK_BOX(root), footer);
        gtk_window_set_child(window_, hints_->overlay(root));
        setup_keyboard();
        gtk_window_present(window_);
        attempt([this] { reload(); });
        focus_library();
    }

private:
    enum class Mode { navigation, normal, insert };
    enum class Pane { library, main, pdf };

    struct PendingTextEdit {
        TextOperator operation;
        std::optional<WordObject> object;
    };

    Library library_;
    References references_;
    std::optional<Reference> snapshot_;
    GtkWindow* window_ = nullptr;
    KeyboardHints* hints_ = nullptr;
    std::unique_ptr<GtkCssProvider, decltype(&g_object_unref)> size_styles_{nullptr, g_object_unref};
    std::unique_ptr<PangoFontDescription, decltype(&pango_font_description_free)>
        base_font_{nullptr, pango_font_description_free};
    int ui_percent_ = 100;
    GtkWindow* import_window_ = nullptr;
    GtkWidget* sidebar_ = nullptr;
    GtkSearchEntry* search_ = nullptr;
    std::string listed_query_;
    GtkListBox* list_ = nullptr;
    GtkLabel* count_ = nullptr;
    GtkLabel* status_ = nullptr;
    GtkLabel* keyboard_status_ = nullptr;
    Mode mode_ = Mode::navigation;
    GtkWidget* editing_field_ = nullptr;
    Pane active_pane_ = Pane::library;
    std::optional<PendingTextEdit> pending_text_edit_;
    GWeakRef library_focus_{};
    GWeakRef main_focus_{};
    GtkLabel* heading_ = nullptr;
    GtkStack* editor_ = nullptr;
    GtkWidget* key_ = nullptr;
    GtkWidget* type_ = nullptr;
    GtkWidget* additional_ = nullptr;
    GtkWidget* save_ = nullptr;
    GtkWidget* discard_ = nullptr;
    GtkWidget* export_current_ = nullptr;
    GtkWidget* import_text_ = nullptr;
    GtkLabel* import_file_label_ = nullptr;
    GtkMenuButton* import_format_menu_ = nullptr;
    int import_format_choice_ = 0;
    GtkCheckButton* replace_imports_ = nullptr;
    GtkWidget* import_button_ = nullptr;
    GtkCheckButton* download_imports_ = nullptr;
    GtkWidget* import_form_ = nullptr;
    GtkWidget* import_progress_ = nullptr;
    GtkLabel* import_progress_label_ = nullptr;
    std::optional<fs::path> import_file_;
    bool importing_ = false;
    std::array<GtkWidget*, editor_fields.size()> fields_{};
    bool populating_ = false;
    bool dirty_ = false;

    GtkPaned* library_split_ = nullptr;
    GtkPaned* reference_split_ = nullptr;
    GtkWidget* preview_ = nullptr;
    GtkWidget* show_pdf_ = nullptr;
    bool preview_position_set_ = false;
    GtkStack* preview_stack_ = nullptr;
    GtkLabel* preview_message_ = nullptr;
    std::optional<PdfView> pdf_;
    GtkWidget* open_pdf_ = nullptr;
    GtkWidget* download_pdf_ = nullptr;
    std::optional<fs::path> document_path_;
    bool downloading_ = false;

    template<class Action>
    void attempt(Action action, GtkWindow* parent = nullptr) {
        try {
            action();
        } catch (const std::exception& error) {
            alert(parent ? parent : window_, "Refpack", error.what());
        }
    }

    static bool within(GtkWidget* widget, GtkWidget* parent) {
        return widget && (widget == parent || gtk_widget_is_ancestor(widget, parent));
    }

    static bool text_control(GtkWidget* focus) {
        return focus && (GTK_IS_EDITABLE(focus) || GTK_IS_TEXT_VIEW(focus));
    }

    void update_keyboard_status() {
        const char* mode = "Navigation";
        if (mode_ == Mode::normal) mode = "Normal";
        else if (mode_ == Mode::insert) mode = "Insert";
        const char* pane = active_pane_ == Pane::library ? "Library" : active_pane_ == Pane::main ? "Main" : "PDF";
        std::unique_ptr<char, decltype(&g_free)> text(nullptr, g_free);
        if (pending_text_edit_) {
            const auto& edit = *pending_text_edit_;
            const char* object = !edit.object ? "" : *edit.object == WordObject::inner ? "i" : "a";
            text.reset(g_strdup_printf("%s · %s · %c%s", mode, pane,
                                       edit.operation == TextOperator::change ? 'c' : 'd', object));
        } else {
            text.reset(g_strdup_printf("%s · %s", mode, pane));
        }
        gtk_label_set_text(keyboard_status_, text.get());
    }

    void set_mode(Mode mode) {
        const bool finished_attachment_edit = mode == Mode::navigation && editing_field_ && !populating_ &&
            (editing_field_ == field_input("file") || editing_field_ == field_input("url"));
        mode_ = mode;
        editing_field_ = mode == Mode::navigation ? nullptr : gtk_window_get_focus(window_);
        pending_text_edit_.reset();
        const bool editable = mode == Mode::insert;
        for (auto* input : {GTK_WIDGET(search_), key_, type_}) {
            gtk_editable_set_editable(GTK_EDITABLE(input), editable);
        }
        for (auto* field : fields_) gtk_text_view_set_editable(GTK_TEXT_VIEW(field), editable);
        gtk_text_view_set_editable(GTK_TEXT_VIEW(additional_), editable);
        update_keyboard_status();
        if (finished_attachment_edit) attempt([this] { update_preview(); });
    }

    void focus_changed() {
        pending_text_edit_.reset();
        pdf_->reset_keys();
        auto* focus = gtk_window_get_focus(window_);
        if (!focus || gtk_widget_get_ancestor(focus, GTK_TYPE_POPOVER)) {
            update_keyboard_status();
            return;
        }
        if (within(focus, sidebar_)) {
            active_pane_ = Pane::library;
            if (auto* row = gtk_widget_get_ancestor(focus, GTK_TYPE_LIST_BOX_ROW)) {
                g_weak_ref_set(&library_focus_, row);
            }
        } else if (within(focus, GTK_WIDGET(editor_))) {
            active_pane_ = Pane::main;
            g_weak_ref_set(&main_focus_, focus);
        } else if (within(focus, preview_)) {
            active_pane_ = Pane::pdf;
        }
        if (mode_ != Mode::navigation && focus != editing_field_) set_mode(Mode::navigation);
        else update_keyboard_status();
    }

    void setup_keyboard() {
        g_signal_connect(window_, "notify::focus-widget", G_CALLBACK(+[](GObject*, GParamSpec*, gpointer data) {
            static_cast<Desktop*>(data)->focus_changed();
        }), this);

        auto enable_mouse_editing = [this](GtkWidget* input) {
            auto* click = gtk_gesture_click_new();
            gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_PRIMARY);
            gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click), GTK_PHASE_CAPTURE);
            g_signal_connect(click, "pressed", G_CALLBACK(+[](GtkGestureClick* gesture, int, double, double, gpointer data) {
                auto* app = static_cast<Desktop*>(data);
                auto* target = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
                if (within(gtk_window_get_focus(app->window_), target) || gtk_widget_grab_focus(target)) {
                    app->set_mode(Mode::insert);
                }
            }), this);
            gtk_widget_add_controller(input, GTK_EVENT_CONTROLLER(click));
        };
        for (auto* input : {GTK_WIDGET(search_), key_, type_, additional_}) enable_mouse_editing(input);
        for (auto* field : fields_) enable_mouse_editing(field);
        set_mode(Mode::navigation);
    }

    void focus_library(GtkListBoxRow* row = nullptr) {
        if (!row) row = gtk_list_box_get_selected_row(list_);
        if (!row) row = gtk_list_box_get_row_at_index(list_, 0);
        gtk_widget_grab_focus(row ? GTK_WIDGET(row) : GTK_WIDGET(search_));
    }

    static bool restore_focus(GWeakRef& saved, GtkWidget* pane) {
        std::unique_ptr<GtkWidget, decltype(&g_object_unref)> previous(
            static_cast<GtkWidget*>(g_weak_ref_get(&saved)), g_object_unref);
        return within(previous.get(), pane) && gtk_widget_get_mapped(previous.get()) &&
               gtk_widget_grab_focus(previous.get());
    }

    void switch_pane(Pane pane) {
        if (pane == Pane::pdf) {
            if (gtk_widget_get_visible(preview_)) attempt([this] { show_pdf(); });
            return;
        }
        auto* root = pane == Pane::library ? sidebar_ : GTK_WIDGET(editor_);
        if (within(gtk_window_get_focus(window_), root)) return;
        set_mode(Mode::navigation);
        if (pane == Pane::library) {
            if (!restore_focus(library_focus_, root)) focus_library();
            return;
        }
        if (restore_focus(main_focus_, root)) return;
        if (gtk_widget_get_mapped(key_) && gtk_widget_grab_focus(key_)) return;
        if (!gtk_widget_child_focus(root, GTK_DIR_TAB_FORWARD)) gtk_widget_grab_focus(root);
    }

    bool resize_pane(guint key) {
        const bool use_pdf_divider = active_pane_ != Pane::library && gtk_widget_get_visible(preview_);
        auto* split = use_pdf_divider ? reference_split_ : library_split_;
        const bool active_on_left = use_pdf_divider ? active_pane_ == Pane::main : active_pane_ == Pane::library;
        constexpr int step = 32;
        int delta;
        switch (gdk_keyval_to_lower(key)) {
        case GDK_KEY_h: delta = -step; break;
        case GDK_KEY_l: delta = step; break;
        case GDK_KEY_j: delta = active_on_left ? -step : step; break;
        case GDK_KEY_k: delta = active_on_left ? step : -step; break;
        default: return false;
        }
        int minimum, maximum;
        g_object_get(split, "min-position", &minimum, "max-position", &maximum, nullptr);
        const int position = std::clamp(gtk_paned_get_position(split) + delta, minimum, maximum);
        gtk_paned_set_position(split, position);
        return true;
    }

    void enter_search() {
        gtk_widget_grab_focus(GTK_WIDGET(search_));
        set_mode(Mode::insert);
    }

    void apply_search() {
        if (listed_query_ != gtk_editable_get_text(GTK_EDITABLE(search_))) update_list();
    }

    void finish_search() {
        set_mode(Mode::navigation);
        attempt([this] {
            apply_search();
            focus_library();
        });
    }

    void enter_field_normal(GtkWidget* focus) {
        set_mode(Mode::normal);
        const TextInput input(focus);
        auto position = input.cursor();
        clamp_normal_cursor(position);
        input.place_cursor(position);
    }

    void navigate(GtkDirectionType direction, GtkWidget* focus) {
        if (active_pane_ == Pane::library &&
            (direction == GTK_DIR_UP || direction == GTK_DIR_DOWN) && within(focus, GTK_WIDGET(list_))) {
            auto* row = gtk_widget_get_ancestor(focus, GTK_TYPE_LIST_BOX_ROW);
            const int index = row ? gtk_list_box_row_get_index(GTK_LIST_BOX_ROW(row)) : -1;
            const int step = direction == GTK_DIR_UP ? -1 : 1;
            if (auto* next = gtk_list_box_get_row_at_index(list_, index + step)) {
                gtk_widget_grab_focus(GTK_WIDGET(next));
            }
            return;
        }
        auto* pane = active_pane_ == Pane::library ? sidebar_ : active_pane_ == Pane::main ? GTK_WIDGET(editor_) : preview_;
        gtk_widget_child_focus(pane, direction);
    }

    bool text_key(GtkWidget* focus, guint key) {
        const auto motion = cursor_motion(key);
        if (pending_text_edit_) {
            const auto edit = *pending_text_edit_;
            if (!edit.object && (key == GDK_KEY_i || key == GDK_KEY_a)) {
                pending_text_edit_->object = key == GDK_KEY_i ? WordObject::inner : WordObject::around;
                update_keyboard_status();
                return true;
            }
            pending_text_edit_.reset();
            update_keyboard_status();
            const bool changing = edit.operation == TextOperator::change;
            if (edit.object && (key == GDK_KEY_w || key == GDK_KEY_W)) {
                edit_word(TextInput(focus), edit.operation, *edit.object, key == GDK_KEY_W);
            } else if (!edit.object && key == (changing ? GDK_KEY_c : GDK_KEY_d)) {
                edit_line(TextInput(focus), edit.operation);
            } else if (!edit.object && motion) {
                edit_motion(TextInput(focus), edit.operation, *motion);
            } else {
                return key == GDK_KEY_Escape || g_unichar_isprint(gdk_keyval_to_unicode(key));
            }
            if (changing) set_mode(Mode::insert);
            return true;
        }
        if (key == GDK_KEY_c || key == GDK_KEY_d) {
            pending_text_edit_ = PendingTextEdit{
                key == GDK_KEY_c ? TextOperator::change : TextOperator::erase, std::nullopt};
            update_keyboard_status();
            return true;
        }
        if (key == GDK_KEY_C || key == GDK_KEY_D) {
            const bool changing = key == GDK_KEY_C;
            edit_motion(TextInput(focus), changing ? TextOperator::change : TextOperator::erase, {TextMotion::line_end});
            if (changing) set_mode(Mode::insert);
            return true;
        }
        if (key == GDK_KEY_j || key == GDK_KEY_k) {
            if (GTK_IS_TEXT_VIEW(focus)) {
                g_signal_emit_by_name(focus, "move-cursor", GTK_MOVEMENT_DISPLAY_LINES, key == GDK_KEY_j ? 1 : -1, FALSE);
            }
            return true;
        }
        if (!motion) return false;
        const TextInput input(focus);
        auto position = input.cursor();
        move_text_iter(position, motion->motion, motion->whole_word);
        clamp_normal_cursor(position);
        input.place_cursor(position);
        return true;
    }

    bool field_key(GtkWidget* focus, guint key, GdkModifierType modifiers) {
        if (!text_control(focus)) return false;
        const bool searching = within(focus, GTK_WIDGET(search_));
        if (modifiers == 0) {
            if (searching && (key == GDK_KEY_Return || key == GDK_KEY_KP_Enter)) {
                finish_search();
                return true;
            }
            if (key == GDK_KEY_Escape) {
                if (mode_ == Mode::insert) enter_field_normal(focus);
                else if (searching) finish_search();
                else set_mode(Mode::navigation);
                return true;
            }
            if (mode_ == Mode::normal && !pending_text_edit_ && key == GDK_KEY_i) {
                set_mode(Mode::insert);
                return true;
            }
        }
        return mode_ == Mode::normal && (modifiers == 0 || modifiers == GDK_SHIFT_MASK) && text_key(focus, key);
    }

    bool ui_size_key(guint key, GdkModifierType state) {
        const auto modifiers = state & gtk_accelerator_get_default_mod_mask();
        if (modifiers != GDK_CONTROL_MASK && modifiers != (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) return false;
        const bool larger = key == GDK_KEY_plus || key == GDK_KEY_equal || key == GDK_KEY_KP_Add;
        if (!larger && key != GDK_KEY_underscore && key != GDK_KEY_minus && key != GDK_KEY_KP_Subtract) return false;
        const int next = std::clamp(ui_percent_ + (larger ? 10 : -10), 70, 180);
        if (next == std::exchange(ui_percent_, next)) return true;

        auto* settings = gtk_widget_get_settings(GTK_WIDGET(window_));
        if (ui_percent_ == 100) {
            gtk_settings_reset_property(settings, "gtk-font-name");
            load_styles(size_styles_.get(), "");
            base_font_.reset();
            return true;
        }
        if (!base_font_) {
            char* name = nullptr;
            g_object_get(settings, "gtk-font-name", &name, nullptr);
            base_font_.reset(pango_font_description_from_string(name ? name : "Sans 10"));
            g_free(name);
        }
        auto font = std::unique_ptr<PangoFontDescription, decltype(&pango_font_description_free)>(
            pango_font_description_copy(base_font_.get()), pango_font_description_free);
        const int base_size = pango_font_description_get_size(base_font_.get());
        const int font_size = (base_size > 0 ? base_size : 10 * PANGO_SCALE) * ui_percent_ / 100;
        if (pango_font_description_get_size_is_absolute(base_font_.get())) {
            pango_font_description_set_absolute_size(font.get(), font_size);
        } else {
            pango_font_description_set_size(font.get(), font_size);
        }
        std::unique_ptr<char, decltype(&g_free)> name(pango_font_description_to_string(font.get()), g_free);
        g_object_set(settings, "gtk-font-name", name.get(), nullptr);

        const auto pixels = [this](int size) { return std::to_string((size * ui_percent_ + 50) / 100) + "px"; };
        const auto css = "button, entry, searchentry { min-height: " + pixels(24) + "; }"
            "button { min-width: " + pixels(16) + "; }"
            "button.image-button { min-width: " + pixels(24) + "; }"
            "image { -gtk-icon-size: " + pixels(16) + "; }";
        load_styles(size_styles_.get(), css.c_str());
        return true;
    }

    bool key_pressed(guint key, GdkModifierType state) {
        auto* focus = gtk_window_get_focus(window_);
        if (focus && gtk_widget_get_ancestor(focus, GTK_TYPE_POPOVER)) return false;
        const auto modifiers = static_cast<GdkModifierType>(state & gtk_accelerator_get_default_mod_mask());
        if (pending_text_edit_ && modifiers != 0 && modifiers != GDK_SHIFT_MASK) {
            pending_text_edit_.reset();
            update_keyboard_status();
        }
        if (ui_size_key(key, modifiers)) return true;
        if (modifiers == (GDK_ALT_MASK | GDK_SHIFT_MASK)) return resize_pane(key);
        if (modifiers == GDK_ALT_MASK) {
            switch (key) {
            case GDK_KEY_d:
                if (!within(focus, preview_)) return false;
                hide_pdf();
                return true;
            case GDK_KEY_h: switch_pane(active_pane_ == Pane::pdf ? Pane::main : Pane::library); return true;
            case GDK_KEY_l: switch_pane(active_pane_ == Pane::library ? Pane::main : Pane::pdf); return true;
            case GDK_KEY_j:
            case GDK_KEY_k: return true; // The panes are side by side.
            default: return false;
            }
        }
        if (modifiers == GDK_CONTROL_MASK && key == GDK_KEY_s) {
            if (gtk_stack_get_visible_child(editor_) == gtk_stack_get_child_by_name(editor_, "form") &&
                gtk_widget_is_sensitive(save_)) {
                attempt([this] { save(); });
            }
            return true;
        }
        if (mode_ != Mode::navigation) return field_key(focus, key, modifiers);
        if (active_pane_ == Pane::pdf && within(focus, preview_)) {
            if (modifiers == 0 && key == GDK_KEY_Escape) {
                hide_pdf();
                return true;
            }
            if (pdf_->zoom_key(key, modifiers)) return true;
            if (within(focus, pdf_->widget()) && pdf_->key_pressed(key, modifiers)) return true;
        }
        if (modifiers != 0) return false;
        switch (key) {
        case GDK_KEY_h: navigate(GTK_DIR_LEFT, focus); return true;
        case GDK_KEY_j: navigate(GTK_DIR_DOWN, focus); return true;
        case GDK_KEY_k: navigate(GTK_DIR_UP, focus); return true;
        case GDK_KEY_l: navigate(GTK_DIR_RIGHT, focus); return true;
        case GDK_KEY_slash: enter_search(); return true;
        case GDK_KEY_e:
            if (!text_control(focus)) return false;
            enter_field_normal(focus);
            return true;
        case GDK_KEY_i:
            if (text_control(focus)) set_mode(Mode::insert);
            else if (active_pane_ == Pane::library) enter_search();
            return true;
        case GDK_KEY_n: attempt([this] { new_reference(); }); return true;
        case GDK_KEY_p:
            if (!gtk_widget_get_mapped(show_pdf_)) return false;
            attempt([this] { show_pdf(); });
            return true;
        default: return false;
        }
    }

    struct BackgroundJob {
        std::function<void()> work;
        std::function<void()> done;
        std::exception_ptr error;
    };

    // Runs work on a worker thread, then done on the GTK main thread.
    void background(std::function<void()> work, std::function<void()> done) {
        auto* job = new BackgroundJob{std::move(work), std::move(done), nullptr};
        auto* task = g_task_new(nullptr, nullptr, +[](GObject*, GAsyncResult* result, gpointer data) {
            auto* app = static_cast<Desktop*>(data);
            auto& job = *static_cast<BackgroundJob*>(g_task_get_task_data(G_TASK(result)));
            app->attempt([&] {
                if (job.error) std::rethrow_exception(job.error);
                job.done();
            });
        }, this);
        g_task_set_task_data(task, job, +[](gpointer data) { delete static_cast<BackgroundJob*>(data); });
        g_task_run_in_thread(task, +[](GTask* task, gpointer, gpointer data, GCancellable*) {
            auto& job = *static_cast<BackgroundJob*>(data);
            try {
                job.work();
            } catch (...) {
                job.error = std::current_exception();
            }
            g_task_return_boolean(task, TRUE);
        });
        g_object_unref(task);
    }

    template<void (Desktop::*Action)()>
    GtkWidget* icon_button(const char* icon, const char* tooltip) {
        auto* widget = gtk_button_new_from_icon_name(icon);
        gtk_widget_set_tooltip_text(widget, tooltip);
        accessible_name(widget, tooltip);
        connect<Action>(widget);
        return widget;
    }

    GtkWidget* field_input(std::string_view name) const {
        for (std::size_t i = 0; i < editor_fields.size(); ++i) {
            if (name == editor_fields[i].name) return fields_[i];
        }
        throw std::logic_error("Unknown editor field");
    }

    template<void (Desktop::*Action)()>
    void connect(GtkWidget* widget) {
        g_signal_connect(widget, "clicked", G_CALLBACK(+[](GtkButton*, gpointer data) {
            auto* app = static_cast<Desktop*>(data);
            app->attempt([&] { (app->*Action)(); });
        }), this);
    }

    template<void (Desktop::*Action)()>
    GtkWidget* button(const char* text) {
        auto* widget = gtk_button_new_with_label(text);
        connect<Action>(widget);
        return widget;
    }

    void after_discard(std::function<void()> action) {
        if (!dirty_) {
            attempt(action);
            return;
        }
        auto* dialog = gtk_alert_dialog_new("Discard unsaved changes?");
        const char* buttons[] = {"Keep Editing", "Discard Changes", nullptr};
        gtk_alert_dialog_set_buttons(dialog, buttons);
        gtk_alert_dialog_set_cancel_button(dialog, 0);
        gtk_alert_dialog_set_default_button(dialog, 0);
        auto* continuation = new std::function<void()>([this, action = std::move(action)] { attempt(action); });
        gtk_alert_dialog_choose(dialog, window_, nullptr, +[](GObject* source, GAsyncResult* result, gpointer data) {
            std::unique_ptr<std::function<void()>> callback(static_cast<std::function<void()>*>(data));
            if (gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(source), result, nullptr) == 1) (*callback)();
        }, continuation);
        g_object_unref(dialog);
    }

    GtkWidget* export_menu(const char* name, bool selection) {
        auto* menu = gtk_menu_button_new();
        gtk_menu_button_set_label(GTK_MENU_BUTTON(menu), name);
        auto* popover = gtk_popover_new();
        gtk_menu_button_set_popover(GTK_MENU_BUTTON(menu), popover);
        auto* choices = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        margins(choices, 6);
        gtk_popover_set_child(GTK_POPOVER(popover), hints_->overlay(choices, GTK_POPOVER(popover)));
        for (const auto& format : export_formats) {
            struct Choice { Desktop* owner; GtkPopover* popover; ExportFormat format; bool selection; };
            auto* choice = new Choice{this, GTK_POPOVER(popover), format, selection};
            auto* entry = gtk_button_new_with_label(format.name);
            gtk_widget_add_css_class(entry, "flat");
            g_signal_connect_data(entry, "clicked", G_CALLBACK(+[](GtkButton*, gpointer data) {
                const auto& choice = *static_cast<Choice*>(data);
                gtk_popover_popdown(choice.popover);
                choice.owner->attempt([&] { choice.owner->start_export(choice.format, choice.selection); });
            }), choice, +[](gpointer data, GClosure*) { delete static_cast<Choice*>(data); }, G_CONNECT_DEFAULT);
            gtk_box_append(GTK_BOX(choices), entry);
        }
        return menu;
    }

    GtkWidget* make_sidebar() {
        auto* sidebar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
        margins(sidebar, 16);
        gtk_widget_set_size_request(sidebar, 235, -1);
        gtk_box_append(GTK_BOX(sidebar), label("Library", "title-1"));
        search_ = GTK_SEARCH_ENTRY(gtk_search_entry_new());
        gtk_search_entry_set_placeholder_text(search_, "Search references");
        accessible_name(GTK_WIDGET(search_), "Search references");
        g_signal_connect(search_, "search-changed", G_CALLBACK(+[](GtkSearchEntry*, gpointer data) {
            auto* app = static_cast<Desktop*>(data);
            app->attempt([&] { app->apply_search(); });
        }), this);
        gtk_box_append(GTK_BOX(sidebar), GTK_WIDGET(search_));

        list_ = GTK_LIST_BOX(gtk_list_box_new());
        gtk_widget_add_css_class(GTK_WIDGET(list_), "boxed-list");
        gtk_list_box_set_placeholder(list_, label("No matching references", "dim-label"));
        g_signal_connect(list_, "row-activated", G_CALLBACK(+[](GtkListBox*, GtkListBoxRow* row, gpointer data) {
            auto* app = static_cast<Desktop*>(data);
            app->attempt([&] { app->select_row(row); });
        }), this);
        auto* list_scroll = scroll(GTK_WIDGET(list_));
        gtk_widget_set_vexpand(list_scroll, TRUE);
        gtk_box_append(GTK_BOX(sidebar), list_scroll);

        auto* bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        count_ = GTK_LABEL(label("", "dim-label"));
        gtk_widget_set_hexpand(GTK_WIDGET(count_), TRUE);
        gtk_box_append(GTK_BOX(bar), GTK_WIDGET(count_));
        gtk_box_append(GTK_BOX(bar), export_menu("Export Library", false));
        gtk_box_append(GTK_BOX(sidebar), bar);
        return sidebar;
    }

    GtkWidget* group(const char* name, GtkWidget* control, GtkWidget* presentation = nullptr) {
        auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        auto* caption = label(name, "heading");
        gtk_label_set_mnemonic_widget(GTK_LABEL(caption), control);
        accessible_name(control, name);
        gtk_box_append(GTK_BOX(box), caption);
        gtk_box_append(GTK_BOX(box), presentation ? presentation : control);
        gtk_widget_set_hexpand(box, TRUE);
        return box;
    }

    void wire_text(GtkWidget* widget) {
        g_signal_connect(text_buffer(widget), "changed", G_CALLBACK(+[](GtkTextBuffer*, gpointer data) {
            static_cast<Desktop*>(data)->changed();
        }), this);
    }

    GtkWidget* make_editor() {
        editor_ = GTK_STACK(gtk_stack_new());
        gtk_widget_set_focusable(GTK_WIDGET(editor_), TRUE);
        auto* empty = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
        gtk_widget_set_halign(empty, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(empty, GTK_ALIGN_CENTER);
        gtk_box_append(GTK_BOX(empty), label("No reference selected", "title-2"));
        gtk_box_append(GTK_BOX(empty), label("Select a reference, add a new one, or import a bibliography.", "dim-label"));
        gtk_stack_add_named(editor_, empty, "empty");

        auto* page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
        margins(page, 18);
        auto* top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        heading_ = GTK_LABEL(label("", "title-2"));
        ellipsize(GTK_WIDGET(heading_), 40);
        gtk_widget_set_hexpand(GTK_WIDGET(heading_), TRUE);
        gtk_box_append(GTK_BOX(top), GTK_WIDGET(heading_));
        show_pdf_ = button<&Desktop::show_pdf>("Open PDF");
        gtk_widget_set_tooltip_text(show_pdf_, "Open PDF in split pane (p)");
        gtk_box_append(GTK_BOX(top), show_pdf_);
        export_current_ = export_menu("Export Reference", true);
        gtk_box_append(GTK_BOX(top), export_current_);
        gtk_box_append(GTK_BOX(page), top);
        auto* details = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);

        auto* grid = gtk_grid_new();
        gtk_grid_set_column_homogeneous(GTK_GRID(grid), TRUE);
        gtk_grid_set_column_spacing(GTK_GRID(grid), 14);
        gtk_grid_set_row_spacing(GTK_GRID(grid), 12);
        gtk_widget_set_margin_end(grid, 4);
        key_ = gtk_entry_new();
        type_ = gtk_entry_new();
        for (auto* entry : {key_, type_}) {
            gtk_editable_set_width_chars(GTK_EDITABLE(entry), 8);
            g_signal_connect(entry, "changed", G_CALLBACK(+[](GtkEditable*, gpointer data) {
                static_cast<Desktop*>(data)->changed();
            }), this);
        }
        gtk_grid_attach(GTK_GRID(grid), group("Citation key", key_), 0, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), group("Entry type", type_), 1, 0, 1, 1);

        int row = 1, column = 0;
        for (std::size_t i = 0; i < editor_fields.size(); ++i) {
            const auto& field = editor_fields[i];
            fields_[i] = text_input(field.label);
            wire_text(fields_[i]);
            auto* scroller = scroll(fields_[i], true);
            gtk_widget_add_css_class(scroller, "refpack-field");
            gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroller), field.height);
            auto* control = scroller;
            if (std::string_view(field.name) == "file") {
                control = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
                gtk_widget_set_hexpand(scroller, TRUE);
                gtk_box_append(GTK_BOX(control), scroller);
                gtk_box_append(GTK_BOX(control), button<&Desktop::attach>("Choose File…"));
            }
            const int width = field.wide ? 2 : 1;
            if (column + width > 2) {
                ++row;
                column = 0;
            }
            gtk_grid_attach(GTK_GRID(grid), group(field.label, fields_[i], control), column, row, width, 1);
            column += width;
        }
        additional_ = text_input("Additional fields");
        gtk_text_view_set_monospace(GTK_TEXT_VIEW(additional_), TRUE);
        wire_text(additional_);
        auto* extra_scroll = scroll(additional_, true);
        gtk_widget_add_css_class(extra_scroll, "refpack-field");
        gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(extra_scroll), 85);
        auto* additional_group = group("Additional fields", additional_, extra_scroll);
        auto* additional_hint = label("Use name = value, with two spaces before each continuation line.", "dim-label");
        gtk_label_set_wrap(GTK_LABEL(additional_hint), TRUE);
        gtk_box_append(GTK_BOX(additional_group), additional_hint);
        gtk_grid_attach(GTK_GRID(grid), additional_group, 0, row + 1, 2, 1);

        auto* form = scroll(grid);
        gtk_widget_set_vexpand(form, TRUE);
        gtk_box_append(GTK_BOX(details), form);
        auto* actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        save_ = button<&Desktop::save>("Save Changes");
        gtk_widget_add_css_class(save_, "suggested-action");
        discard_ = button<&Desktop::reload_reference>("Revert");
        gtk_box_append(GTK_BOX(actions), save_);
        gtk_box_append(GTK_BOX(actions), discard_);
        gtk_box_append(GTK_BOX(details), actions);
        gtk_widget_set_vexpand(details, TRUE);
        gtk_box_append(GTK_BOX(page), details);
        gtk_stack_add_named(editor_, page, "form");
        return GTK_WIDGET(editor_);
    }

    GtkWidget* make_preview() {
        auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
        margins(box, 12);
        auto* bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        auto* page_label = label("", "dim-label");
        gtk_widget_set_hexpand(page_label, TRUE);
        ellipsize(page_label, 24);
        gtk_box_append(GTK_BOX(bar), page_label);
        download_pdf_ = button<&Desktop::download_pdf>("Download PDF");
        gtk_widget_add_css_class(download_pdf_, "suggested-action");
        open_pdf_ = icon_button<&Desktop::open_pdf>("document-open-symbolic", "Open in default PDF viewer");
        gtk_box_append(GTK_BOX(bar), download_pdf_);
        gtk_box_append(GTK_BOX(bar), open_pdf_);
        gtk_box_append(GTK_BOX(bar), icon_button<&Desktop::hide_pdf>("window-close-symbolic", "Close PDF pane (Alt+d or Esc)"));
        gtk_box_append(GTK_BOX(box), bar);

        preview_stack_ = GTK_STACK(gtk_stack_new());
        gtk_widget_add_css_class(GTK_WIDGET(preview_stack_), "refpack-preview");
        gtk_widget_set_vexpand(GTK_WIDGET(preview_stack_), TRUE);
        gtk_widget_set_focusable(GTK_WIDGET(preview_stack_), TRUE);
        pdf_.emplace(GTK_LABEL(page_label));
        gtk_widget_set_tooltip_text(pdf_->canvas(),
            "j / k: Scroll    gg / G: Top / Bottom\n"
            "Ctrl+d / Ctrl+u: Half page    Ctrl+f / Ctrl+b: Full page\n"
            "+ / −: Zoom    h / l: Pan left / right when zoomed");
        gtk_stack_add_named(preview_stack_, pdf_->widget(), "document");
        preview_message_ = GTK_LABEL(label("", "dim-label"));
        gtk_label_set_wrap(preview_message_, TRUE);
        gtk_label_set_wrap_mode(preview_message_, PANGO_WRAP_WORD_CHAR);
        gtk_label_set_justify(preview_message_, GTK_JUSTIFY_CENTER);
        gtk_label_set_xalign(preview_message_, 0.5);
        gtk_widget_set_valign(GTK_WIDGET(preview_message_), GTK_ALIGN_CENTER);
        gtk_stack_add_named(preview_stack_, GTK_WIDGET(preview_message_), "message");
        gtk_box_append(GTK_BOX(box), GTK_WIDGET(preview_stack_));
        return box;
    }

    void show_pdf() {
        if (!gtk_widget_get_mapped(show_pdf_)) return;
        if (!gtk_widget_get_visible(preview_)) {
            gtk_widget_set_visible(preview_, TRUE);
            if (!preview_position_set_) {
                gtk_paned_set_position(reference_split_, gtk_widget_get_width(GTK_WIDGET(reference_split_)) / 2);
                preview_position_set_ = true;
            }
        }
        update_preview();
        gtk_widget_grab_focus(gtk_stack_get_visible_child(preview_stack_) == pdf_->widget()
                              ? pdf_->canvas() : GTK_WIDGET(preview_stack_));
    }

    void hide_pdf() {
        if (!gtk_widget_get_visible(preview_)) return;
        if (within(gtk_window_get_focus(window_), preview_)) {
            if (!gtk_widget_get_mapped(show_pdf_) || !gtk_widget_grab_focus(show_pdf_)) focus_library();
        }
        gtk_widget_set_visible(preview_, FALSE);
        close_document();
    }

    // The attachment named in the editor, which may not be saved yet.
    std::optional<fs::path> attachment() const {
        auto text = trim(contents(field_input("file")));
        if (text.empty() || text.find("://") != text.npos) return std::nullopt;
        if (text == "~" || text.starts_with("~/")) {
            const char* home = g_get_home_dir();
            return path_from_utf8(home) / path_from_utf8(text.size() > 2 ? text.substr(2) : "");
        }
        auto path = path_from_utf8(text);
        if (path.is_relative()) path = library_.path().parent_path() / path;
        return path.lexically_normal();
    }

    void close_document() {
        if (document_path_) pdf_->set_document(nullptr);
        document_path_.reset();
    }

    void preview_message(const std::string& text) {
        gtk_label_set_text(preview_message_, text.c_str());
        gtk_stack_set_visible_child_name(preview_stack_, "message");
    }

    void update_preview() {
        if (!gtk_widget_get_visible(preview_)) return;
        const auto path = attachment();
        std::error_code missing;
        const bool exists = path && fs::is_regular_file(*path, missing);
        const bool downloadable = snapshot_ && pdf_url(contents(field_input("url"))) && !exists;
        gtk_widget_set_visible(download_pdf_, downloadable);
        gtk_widget_set_sensitive(download_pdf_, !downloading_);
        gtk_widget_set_sensitive(open_pdf_, exists);
        if (downloading_) return preview_message("Downloading PDF…");
        if (!exists) {
            close_document();
            const auto hint = downloadable ? "Download it from its URL to " + path_text(attachment_directory())
                                               + " to preview it here."
                                           : std::string{};
            if (path) return preview_message("Attachment not found:\n" + path_text(*path) + "\n\n" + hint);
            if (downloadable) return preview_message("This PDF has not been downloaded yet.\n" + hint);
            return preview_message("No PDF attached.\nChoose an attachment in Details, or set a URL ending in .pdf.");
        }
        if (document_path_ != path) {
            close_document();
            GError* error = nullptr;
            std::unique_ptr<char, decltype(&g_free)> uri(
                g_filename_to_uri(fs::absolute(*path).c_str(), nullptr, &error), g_free);
            std::unique_ptr<PopplerDocument, decltype(&g_object_unref)> document(
                uri ? poppler_document_new_from_file(uri.get(), nullptr, &error) : nullptr, g_object_unref);
            if (!document) {
                std::string reason = error ? error->message : "Unknown error";
                if (error) g_error_free(error);
                return preview_message("Cannot preview " + path_text(path->filename()) + ":\n" + reason);
            }
            pdf_->set_document(document.get());
            document_path_ = path;
        }
        if (!pdf_->has_pages()) return preview_message("This PDF has no pages.");
        gtk_stack_set_visible_child_name(preview_stack_, "document");
    }

    void open_pdf() {
        const auto path = attachment();
        if (!path) return;
        auto* file = g_file_new_for_path(fs::absolute(*path).c_str());
        auto* launcher = gtk_file_launcher_new(file);
        gtk_file_launcher_launch(launcher, window_, nullptr, +[](GObject* source, GAsyncResult* result, gpointer data) {
            GError* error = nullptr;
            if (!gtk_file_launcher_launch_finish(GTK_FILE_LAUNCHER(source), result, &error) && error) {
                if (!g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED)) {
                    alert(GTK_WINDOW(data), "Cannot open the PDF", error->message);
                }
                g_error_free(error);
            }
            g_object_unref(data);
        }, g_object_ref(window_));
        g_object_unref(launcher);
        g_object_unref(file);
    }

    void download_pdf() {
        if (!snapshot_ || downloading_) return;
        if (dirty_) throw std::runtime_error("Save or revert your changes before downloading the PDF.");
        auto entries = std::make_shared<std::vector<Reference>>(1, *snapshot_);
        auto results = std::make_shared<std::vector<DownloadResult>>();
        const auto directory = attachment_directory();
        downloading_ = true;
        update_preview();
        background([entries, results, directory] { *results = download_pdfs(*entries, directory); },
                   [this, entries, results] {
            downloading_ = false;
            if (results->empty()) return update_preview();
            const auto& result = results->front();
            if (result.status == DownloadResult::Status::failed) {
                update_preview();
                throw std::runtime_error(describe(result));
            }
            const auto& key = entries->front().key;
            library_.update([&](References& references) {
                const auto found = references.find(key);
                if (found == references.end()) throw std::runtime_error(key + " was removed from the library.");
                found->second.set("file", path_text(result.path));
            });
            reload();
            update_preview();
            gtk_label_set_text(status_, "PDF downloaded");
        });
    }

    void changed() {
        if (populating_) return;
        dirty_ = true;
        gtk_widget_set_sensitive(save_, TRUE);
        gtk_widget_set_sensitive(discard_, TRUE);
        gtk_label_set_text(status_, "Unsaved changes");
    }

    void update_list() {
        hints_->cancel();
        listed_query_ = gtk_editable_get_text(GTK_EDITABLE(search_));
        auto* focus = gtk_window_get_focus(window_);
        auto* focused = focus ? gtk_widget_get_ancestor(focus, GTK_TYPE_LIST_BOX_ROW) : nullptr;
        const bool restore_focus = within(focused, GTK_WIDGET(list_));
        const std::string focused_key = restore_focus
            ? static_cast<const char*>(g_object_get_data(G_OBJECT(focused), "refpack-key")) : "";
        GtkListBoxRow* current = nullptr;
        GtkListBoxRow* cursor = nullptr;
        while (auto* row = gtk_list_box_get_row_at_index(list_, 0)) {
            gtk_list_box_remove(list_, GTK_WIDGET(row));
        }
        std::size_t visible = 0;
        for (const auto& [key, reference] : references_) {
            if (!matches(reference, listed_query_)) continue;
            auto* row = GTK_LIST_BOX_ROW(gtk_list_box_row_new());
            g_object_set_data_full(G_OBJECT(row), "refpack-key", g_strdup(key.c_str()), g_free);
            auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
            margins(box, 10);
            auto* row_title = label(title(reference).c_str(), "heading");
            ellipsize(row_title, 35);
            gtk_box_append(GTK_BOX(box), row_title);
            auto subtitle = key;
            for (const auto* field : {"year", "author"}) {
                if (auto text = display_text(reference.field(field)); !text.empty()) {
                    subtitle += "  ·  ";
                    subtitle += text;
                }
            }
            auto* row_subtitle = label(subtitle.c_str(), "dim-label");
            ellipsize(row_subtitle, 35);
            gtk_box_append(GTK_BOX(box), row_subtitle);
            gtk_list_box_row_set_child(row, box);
            gtk_list_box_append(list_, GTK_WIDGET(row));
            if (snapshot_ && snapshot_->key == key) current = row;
            if (focused_key == key) cursor = row;
            ++visible;
        }
        if (current) gtk_list_box_select_row(list_, current);
        if (restore_focus) focus_library(cursor);
        auto counter = std::to_string(visible);
        if (visible != references_.size()) counter += " of " + std::to_string(references_.size());
        counter += visible == 1 && visible == references_.size() ? " reference" : " references";
        gtk_label_set_text(count_, counter.c_str());
    }

    void show_reference(const Reference* reference, bool creating = false) {
        snapshot_ = reference ? std::optional(*reference) : std::nullopt;
        dirty_ = false;
        gtk_label_set_text(status_, "");
        if (reference || creating) {
            const Reference empty;
            const auto& shown = snapshot_ ? *snapshot_ : empty;
            populating_ = true;
            gtk_label_set_text(heading_, creating ? "New Reference" : title(shown).c_str());
            gtk_editable_set_text(GTK_EDITABLE(key_), shown.key.c_str());
            gtk_editable_set_text(GTK_EDITABLE(type_), shown.type.c_str());
            for (std::size_t i = 0; i < fields_.size(); ++i) {
                set_contents(fields_[i], shown.field(editor_fields[i].name));
            }
            set_contents(additional_, serialize_additional(shown));
            populating_ = false;
            gtk_button_set_label(GTK_BUTTON(save_), creating ? "Add Reference" : "Save Changes");
            gtk_widget_set_sensitive(save_, creating);
            gtk_widget_set_sensitive(discard_, FALSE);
            gtk_widget_set_visible(export_current_, !creating);
        }
        gtk_stack_set_visible_child_name(editor_, reference || creating ? "form" : "empty");
        update_list();
        if (reference || creating) update_preview();
        else hide_pdf();
    }

    void select_row(GtkListBoxRow* row) {
        const auto* row_key = static_cast<const char*>(g_object_get_data(G_OBJECT(row), "refpack-key"));
        if (!row_key || (snapshot_ && snapshot_->key == row_key)) return;
        const std::string key(row_key);
        if (dirty_) update_list();
        after_discard([this, key] {
            if (auto found = references_.find(key); found != references_.end()) show_reference(&found->second);
        });
    }

    void reload(std::string_view requested = {}) {
        const std::string key = requested.empty() && snapshot_ ? snapshot_->key : std::string(requested);
        references_ = library_.read();
        if (dirty_) {
            update_list();
            return;
        }
        const auto found = references_.find(key);
        if (found != references_.end()) show_reference(&found->second);
        else show_reference(references_.empty() ? nullptr : &references_.begin()->second);
    }

    void refresh() {
        reload();
        if (!dirty_) gtk_label_set_text(status_, "Library refreshed");
    }

    void new_reference() {
        after_discard([this] {
            show_reference(nullptr, true);
            gtk_widget_grab_focus(key_);
            set_mode(Mode::insert);
        });
    }

    void reload_reference() {
        after_discard([this] {
            if (!snapshot_) {
                show_reference(nullptr, true);
                return;
            }
            auto fresh = library_.read();
            auto key = snapshot_->key;
            references_ = std::move(fresh);
            const auto found = references_.find(key);
            show_reference(found == references_.end() ? nullptr : &found->second);
        });
    }

    void save() {
        Reference entry{trim(gtk_editable_get_text(GTK_EDITABLE(key_))),
                        lower(trim(gtk_editable_get_text(GTK_EDITABLE(type_)))), {}};
        for (std::size_t i = 0; i < fields_.size(); ++i) {
            entry.set(editor_fields[i].name, contents(fields_[i]));
        }
        parse_additional(entry, contents(additional_));
        const auto key = entry.key;
        library_.update([&](References& references) {
            if (!snapshot_) {
                insert(references, std::move(entry));
                return;
            }
            auto previous = references.find(snapshot_->key);
            if (previous == references.end() || previous->second.type != snapshot_->type
                || previous->second.fields != snapshot_->fields) {
                throw std::runtime_error("This reference changed on disk. Revert to load the saved version before editing.");
            }
            replace(references, snapshot_->key, std::move(entry));
        });
        dirty_ = false;
        reload(key);
        gtk_label_set_text(status_, "Reference saved");
    }

    void attach() {
        choose_file(window_, "Choose an Attachment", [this](const fs::path& file) {
            set_contents(field_input("file"), path_text(file));
            if (!snapshot_ && std::string_view(gtk_editable_get_text(GTK_EDITABLE(key_))).empty()) {
                gtk_editable_set_text(GTK_EDITABLE(key_), attachment_key(file, references_).c_str());
            }
            if (!snapshot_ && contents(fields_.front()).empty()) {
                set_contents(fields_.front(), path_text(file.stem()));
            }
            update_preview();
        });
    }

    void start_export(const ExportFormat& format, bool selection) {
        const auto key = selection && snapshot_ ? snapshot_->key : std::string{};
        auto filename = key.empty() ? "references" : key;
        for (char& c : filename) {
            if (std::string_view("/\\<>:\"|?*").find(c) != std::string_view::npos) c = '_';
        }
        filename += format.extension;
        const auto data = export_references(library_.read(), format.format, key);
        choose_file(window_, "Export References", [this, data](const fs::path& file) {
            write_export(library_, file, data);
            gtk_label_set_text(status_, "Export complete");
        }, filename.c_str());
    }

    GtkWidget* make_import_format_menu(KeyboardHints& hints) {
        constexpr std::array formats = {"Detect format", "BibTeX", "MEPML"};
        import_format_choice_ = 0;
        import_format_menu_ = GTK_MENU_BUTTON(gtk_menu_button_new());
        gtk_menu_button_set_label(import_format_menu_, formats.front());
        auto* popover = GTK_POPOVER(gtk_popover_new());
        gtk_menu_button_set_popover(import_format_menu_, GTK_WIDGET(popover));
        auto* choices = GTK_LIST_BOX(gtk_list_box_new());
        for (const auto* name : formats) {
            auto* option = label(name);
            margins(option, 8);
            gtk_list_box_append(choices, option);
        }
        gtk_list_box_select_row(choices, gtk_list_box_get_row_at_index(choices, 0));
        g_signal_connect(choices, "row-activated", G_CALLBACK(+[](GtkListBox*, GtkListBoxRow* row, gpointer data) {
            auto& app = *static_cast<Desktop*>(data);
            app.import_format_choice_ = gtk_list_box_row_get_index(row);
            auto* option = GTK_LABEL(gtk_list_box_row_get_child(row));
            gtk_menu_button_set_label(app.import_format_menu_, gtk_label_get_text(option));
            gtk_menu_button_popdown(app.import_format_menu_);
        }), this);
        gtk_popover_set_child(popover, hints.overlay(GTK_WIDGET(choices), popover));
        return GTK_WIDGET(import_format_menu_);
    }

    void open_import() {
        if (import_window_) return;
        import_file_.reset();
        importing_ = false;
        import_window_ = GTK_WINDOW(gtk_window_new());
        gtk_window_set_title(import_window_, "Import Bibliography");
        gtk_window_set_default_size(import_window_, 540, 400);
        gtk_window_set_transient_for(import_window_, window_);
        gtk_window_set_modal(import_window_, TRUE);
        gtk_window_set_destroy_with_parent(import_window_, TRUE);
        auto& hints = KeyboardHints::attach(import_window_, [this](guint key, GdkModifierType state, bool) {
            return ui_size_key(key, state);
        });
        g_signal_connect(import_window_, "close-request", G_CALLBACK(+[](GtkWindow*, gpointer data) -> gboolean {
            auto* app = static_cast<Desktop*>(data);
            // Keep the dialog open until downloads finish and the import is saved.
            if (app->importing_) return TRUE;
            app->import_window_ = nullptr;
            return FALSE;
        }), this);

        auto* outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
        margins(outer, 18);
        auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
        gtk_widget_set_vexpand(box, TRUE);
        import_form_ = box;
        gtk_box_append(GTK_BOX(outer), box);
        auto* row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_box_append(GTK_BOX(row), button<&Desktop::choose_import>("Choose File…"));
        import_file_label_ = GTK_LABEL(label("No file selected", "dim-label"));
        gtk_label_set_wrap(import_file_label_, TRUE);
        gtk_label_set_wrap_mode(import_file_label_, PANGO_WRAP_WORD_CHAR);
        gtk_label_set_xalign(import_file_label_, 0);
        gtk_widget_set_hexpand(GTK_WIDGET(import_file_label_), TRUE);
        gtk_box_append(GTK_BOX(row), GTK_WIDGET(import_file_label_));
        gtk_box_append(GTK_BOX(row), button<&Desktop::clear_import>("Clear"));
        gtk_box_append(GTK_BOX(box), row);

        gtk_box_append(GTK_BOX(box), group("Format", make_import_format_menu(hints)));
        import_text_ = text_input("Or paste citations");
        gtk_text_view_set_monospace(GTK_TEXT_VIEW(import_text_), TRUE);
        auto* text = scroll(import_text_, true);
        gtk_widget_set_vexpand(text, TRUE);
        gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(text), 118);
        gtk_box_append(GTK_BOX(box), group("Or paste citations", import_text_, text));

        replace_imports_ = GTK_CHECK_BUTTON(gtk_check_button_new_with_label("Replace matching references instead of merging"));
        gtk_widget_set_tooltip_text(GTK_WIDGET(replace_imports_),
                                    "Otherwise references already in the library keep their values and only gain missing fields");
        gtk_box_append(GTK_BOX(box), GTK_WIDGET(replace_imports_));
        std::string download_label = "Download linked PDFs to ";
        try {
            download_label += path_text(attachment_directory());
        } catch (const std::exception&) {
            download_label += "~/refpack";
        }
        download_imports_ = GTK_CHECK_BUTTON(gtk_check_button_new_with_label(download_label.c_str()));
        gtk_check_button_set_active(download_imports_, TRUE);
        gtk_widget_set_tooltip_text(GTK_WIDGET(download_imports_),
                                    "Download each url ending in .pdf and attach it to its reference");
        gtk_box_append(GTK_BOX(box), GTK_WIDGET(download_imports_));

        auto* actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        import_progress_ = gtk_spinner_new();
        gtk_widget_set_visible(import_progress_, FALSE);
        gtk_box_append(GTK_BOX(actions), import_progress_);
        import_progress_label_ = GTK_LABEL(label("", "dim-label"));
        gtk_widget_set_hexpand(GTK_WIDGET(import_progress_label_), TRUE);
        gtk_box_append(GTK_BOX(actions), GTK_WIDGET(import_progress_label_));
        gtk_box_append(GTK_BOX(actions), button<&Desktop::close_import>("Cancel"));
        import_button_ = button<&Desktop::submit_import>("Import");
        gtk_widget_add_css_class(import_button_, "suggested-action");
        gtk_box_append(GTK_BOX(actions), import_button_);
        gtk_box_append(GTK_BOX(outer), actions);
        gtk_window_set_child(import_window_, hints.overlay(outer));
        gtk_window_set_default_widget(import_window_, import_button_);
        gtk_window_present(import_window_);
    }

    Format import_format(std::string_view text) const {
        if (import_format_choice_ == 1) return Format::bibtex;
        if (import_format_choice_ == 2) return Format::mepml;
        if (import_file_) return format_from_path(*import_file_);
        return text.find("\\citation(") != text.npos ? Format::mepml : Format::bibtex;
    }

    void choose_import() {
        choose_file(import_window_, "Choose a Bibliography", [this](const fs::path& file) {
            import_file_ = file;
            // Choosing a file does not import it, so say what Import will do.
            auto summary = path_text(file.filename());
            try {
                const auto entries = parse_import(read_file(file), import_format({}));
                const auto count = entries.size();
                summary += ": " + std::to_string(count) + (count == 1 ? " reference" : " references")
                         + " ready to import";
                const auto pdfs = std::ranges::count_if(entries, [](const Reference& reference) {
                    return pdf_url(reference.field("url"));
                });
                if (pdfs) summary += ", " + std::to_string(pdfs) + (pdfs == 1 ? " with a PDF link" : " with PDF links");
                const auto library = library_.read();
                const auto known = std::ranges::count_if(entries, [&](const Reference& reference) {
                    return library.contains(reference.key);
                });
                if (known) summary += " (" + std::to_string(known) + " already in the library will be merged)";
            } catch (const std::exception& error) {
                summary += ": " + std::string(error.what());
            }
            gtk_label_set_text(import_file_label_, summary.c_str());
            gtk_widget_remove_css_class(GTK_WIDGET(import_file_label_), "dim-label");
            gtk_widget_set_tooltip_text(GTK_WIDGET(import_file_label_), path_text(file).c_str());
            gtk_widget_grab_focus(import_button_);
        });
    }

    void clear_import() {
        import_file_.reset();
        gtk_label_set_text(import_file_label_, "No file selected");
        gtk_widget_add_css_class(GTK_WIDGET(import_file_label_), "dim-label");
        gtk_widget_set_tooltip_text(GTK_WIDGET(import_file_label_), nullptr);
    }

    void close_import() {
        if (importing_ || !import_window_) return;
        auto* window = std::exchange(import_window_, nullptr);
        gtk_window_destroy(window);
    }

    void set_importing(bool busy, const std::string& message = {}) {
        importing_ = busy;
        if (!import_window_) return;
        gtk_widget_set_sensitive(import_form_, !busy);
        gtk_widget_set_sensitive(import_button_, !busy);
        gtk_widget_set_visible(import_progress_, busy);
        gtk_spinner_set_spinning(GTK_SPINNER(import_progress_), busy);
        gtk_label_set_text(import_progress_label_, message.c_str());
    }

    void submit_import() {
        attempt([this] {
            if (importing_) return;
            auto text = contents(import_text_);
            if (import_file_) {
                if (!trim(text).empty()) throw std::runtime_error("Choose a file or paste citations.");
                text = read_file(*import_file_);
            } else if (trim(text).empty()) {
                throw std::runtime_error("Choose a file or paste citations to import.");
            }
            auto entries = parse_import(text, import_format(text));
            if (import_file_) resolve_attachments(entries, import_file_->parent_path());
            const auto mode = gtk_check_button_get_active(replace_imports_) ? ImportMode::replace : ImportMode::merge;
            const auto existing = library_.read();
            // Validate before spending time on downloads.
            auto check = existing;
            import_references(check, entries, mode);
            if (mode == ImportMode::merge) adopt_attachments(entries, existing);
            const auto pdfs = std::ranges::count_if(entries, [](const Reference& reference) {
                return pdf_url(reference.field("url")) && !attachment_exists(reference.field("file"));
            });
            if (!gtk_check_button_get_active(download_imports_) || pdfs == 0) {
                finish_import(std::move(entries), mode, {});
                return;
            }
            const auto directory = attachment_directory();
            auto shared = std::make_shared<std::vector<Reference>>(std::move(entries));
            auto results = std::make_shared<std::vector<DownloadResult>>();
            set_importing(true, "Downloading " + std::to_string(pdfs) + (pdfs == 1 ? " PDF…" : " PDFs…"));
            background([shared, results, directory] { *results = download_pdfs(*shared, directory); },
                       [this, shared, results, mode] {
                set_importing(false);
                finish_import(std::move(*shared), mode, *results);
            });
        }, import_window_);
    }

    void finish_import(std::vector<Reference> entries, ImportMode mode, const std::vector<DownloadResult>& downloads) {
        attempt([&] {
            ImportSummary summary;
            library_.update([&](References& references) {
                summary = import_references(references, std::move(entries), mode);
            });
            close_import();
            reload();
            auto message = "Import complete: " + describe(summary);
            std::size_t saved = 0;
            std::string failures;
            for (const auto& result : downloads) {
                if (result.status == DownloadResult::Status::failed) failures += describe(result) + "\n";
                else ++saved;
            }
            if (!downloads.empty()) message += ", " + std::to_string(saved) + " of " + std::to_string(downloads.size()) + " PDFs saved";
            if (!dirty_) gtk_label_set_text(status_, message.c_str());
            if (!failures.empty()) alert(window_, "Some PDFs could not be downloaded", failures.c_str());
        }, import_window_);
    }
};
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h")) {
        std::cout << "Usage: refpack-gui [--library PATH]\n";
        return 0;
    }
    try {
        auto path = [&] {
            if (argc == 1) return default_library();
            if (argc == 3 && std::string_view(argv[1]) == "--library" && *argv[2]) return path_from_utf8(argv[2]);
            throw std::runtime_error("Usage: refpack-gui [--library PATH]");
        }();
        Desktop desktop{Library(std::move(path))};
#ifdef REFPACK_GTK_DATA_DIR
        // GTK's schemas may live in a separate package data directory.
        const auto* existing = g_getenv("XDG_DATA_DIRS");
        const auto data_dirs = std::string(REFPACK_GTK_DATA_DIR) + G_SEARCHPATH_SEPARATOR
                             + (existing && *existing ? existing : "/usr/local/share:/usr/share");
        g_setenv("XDG_DATA_DIRS", data_dirs.c_str(), TRUE);
#endif
        auto* application = gtk_application_new("org.refpack.Refpack", G_APPLICATION_NON_UNIQUE);
        g_signal_connect(application, "activate", G_CALLBACK(+[](GtkApplication* application, gpointer data) {
            try {
                static_cast<Desktop*>(data)->activate(application);
            } catch (const std::exception& error) {
                std::cerr << "refpack-gui: " << error.what() << '\n';
                g_application_quit(G_APPLICATION(application));
            }
        }), &desktop);
        // Refpack's options are parsed above. GTK only needs the executable name.
        const auto status = g_application_run(G_APPLICATION(application), 1, argv);
        g_object_unref(application);
        return status;
    } catch (const std::exception& error) {
        std::cerr << "refpack-gui: " << error.what() << '\n';
        return 1;
    }
}
