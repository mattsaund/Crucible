// SPDX-License-Identifier: MIT
//
// What WebKitGTK has to be told before the first window is made. Shared by
// Crucible and crucible-app, which draw their windows the same way.
#pragma once

#if !defined(_WIN32) && !defined(__APPLE__)

#include <glib.h>
#include <gtk/gtk.h>
#include <unistd.h>
#include <webkit2/webkit2.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

#include "webkit_choice.hpp"

namespace crucible::gui {

namespace webkit_detail {

/// What a window that the desktop refused starts again with.
inline char**      relaunch = nullptr;
inline std::string refused_file;
inline std::string refused_key;

/// GTK says this and ends the process when the desktop has refused what the
/// window sent it, which is how the GPU renderer fails on NVIDIA's driver:
/// "Error 71 (Protocol error) dispatching to Wayland display." It is the one
/// moment to do something about it, so the program starts over in the same
/// process, drawing on the processor, and remembers not to try again until
/// the driver or WebKit has changed.
inline void on_gdk_message(const gchar* domain, GLogLevelFlags level, const gchar* message, gpointer) {
    if (relaunch != nullptr && message != nullptr
        && std::strstr(message, "dispatching to Wayland display") != nullptr) {
        char** const argv = relaunch;
        relaunch          = nullptr;
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(refused_file).parent_path(), ec);
        std::ofstream(refused_file, std::ios::trunc) << refused_key;
        ::setenv("WEBKIT_DISABLE_DMABUF_RENDERER", "1", 1);
        ::execv("/proc/self/exe", argv);
    }
    g_log_default_handler(domain, level, message, nullptr);
}

inline std::string read_text(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

/// Where the window will be: GTK takes Wayland when there is one, unless told
/// otherwise.
inline bool on_wayland() {
    const char* const display = std::getenv("WAYLAND_DISPLAY");
    if (display == nullptr || *display == '\0') {
        return false;
    }
    const char* const backend = std::getenv("GDK_BACKEND");
    return backend == nullptr || *backend == '\0' || std::strncmp(backend, "wayland", 7) == 0
        || std::strncmp(backend, "*", 1) == 0;
}

}  // namespace webkit_detail

/// Draw on the GPU where that works, and on the processor where it does not.
///
/// A window drawn on the processor is every pixel of it, every frame: on a 4K
/// display at 150% that is about 15 million of them, and scrolling a chat ran
/// at 31 frames a second where the GPU holds the display's rate on less than
/// half the CPU. It was turned off for all of NVIDIA in 0.9.2, because driver
/// 615 on a Wayland desktop ended the program at the window's first frame.
/// From driver 620 it is on, and if the desktop still refuses it the program
/// starts itself again without it. An X11 window, an older driver, or anybody
/// who has set WEBKIT_DISABLE_DMABUF_RENDERER keeps what they had.
///
/// Called first thing in main(): setting the environment is only safe before
/// there is a second thread to read it.
inline void choose_webkit_renderer(char** argv) {
    std::error_code ec;
    const std::string nvidia = nvidia_version_in(webkit_detail::read_text("/proc/driver/nvidia/version"));

    std::filesystem::path cache;
    if (const char* const set = std::getenv("XDG_CACHE_HOME"); set != nullptr && *set != '\0') {
        cache = set;
    } else if (const char* const home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        cache = std::filesystem::path(home) / ".cache";
    }
    const std::string key = nvidia + " " + std::to_string(webkit_get_major_version()) + "."
                          + std::to_string(webkit_get_minor_version()) + "."
                          + std::to_string(webkit_get_micro_version());
    const std::filesystem::path refused = cache / "crucible" / "webkit-gpu-refused";

    switch (webkit_renderer_for(std::getenv("WEBKIT_DISABLE_DMABUF_RENDERER") != nullptr, nvidia,
                                webkit_detail::on_wayland(),
                                !cache.empty() && webkit_detail::read_text(refused) == key)) {
    case WebkitRenderer::Leave:
        break;
    case WebkitRenderer::Off:
        ::setenv("WEBKIT_DISABLE_DMABUF_RENDERER", "1", 0);
        break;
    case WebkitRenderer::Try:
        webkit_detail::relaunch     = argv;
        webkit_detail::refused_file = refused.string();
        webkit_detail::refused_key  = key;
        g_log_set_handler("Gdk", G_LOG_LEVEL_MESSAGE, webkit_detail::on_gdk_message, nullptr);
        break;
    }
}

namespace webkit_detail {

/// What is painted where there is no page yet, and until when.
struct Behind {
    GtkWidget* window = nullptr;
    GtkWidget* page   = nullptr;
    GdkRGBA    color{};
    /// By the monotonic clock. Until the page has loaded, to begin with.
    gint64     until  = G_MAXINT64;
    int        width  = 0;
    int        height = 0;
};

/// How long a page has to draw itself, or to draw itself at a new size.
inline constexpr gint64 kDrawsWithin = G_USEC_PER_SEC;

inline gboolean paint_behind(GtkWidget*, cairo_t* cr, gpointer data) {
    const auto* const behind = static_cast<const Behind*>(data);
    if (g_get_monotonic_time() < behind->until) {
        gdk_cairo_set_source_rgba(cr, &behind->color);
        cairo_paint(cr);
    }
    return FALSE;   // and then the page, over it
}

/// After the window has laid itself out, since it says it is see-through each
/// time it does: it goes by its own background, which it no longer has.
inline void on_window_sized(GtkWidget*, GdkRectangle*, gpointer data) {
    auto* const behind = static_cast<Behind*>(data);
    GdkWindow* const surface = gtk_widget_get_window(behind->window);
    GtkAllocation    page{};
    gtk_widget_get_allocation(behind->page, &page);
    if (surface != nullptr) {
        const cairo_rectangle_int_t covered{page.x, page.y, page.width, page.height};
        cairo_region_t* const       region = cairo_region_create_rectangle(&covered);
        gdk_window_set_opaque_region(surface, region);
        cairo_region_destroy(region);
    }
    if (page.width != behind->width || page.height != behind->height) {
        behind->width  = page.width;
        behind->height = page.height;
        behind->until  = std::max(behind->until, g_get_monotonic_time() + kDrawsWithin);
    }
}

inline void on_page_load(WebKitWebView*, WebKitLoadEvent event, gpointer data) {
    if (event == WEBKIT_LOAD_FINISHED) {
        static_cast<Behind*>(data)->until = g_get_monotonic_time() + kDrawsWithin;
    }
}

}  // namespace webkit_detail

/// The page covers the whole window, so nothing is painted behind it.
///
/// GTK fills a window with its theme's color before what is in it draws, on
/// the processor, for every frame: at 4K and 150% that is 15 million pixels
/// under a page that hides all of them. It took five of the six milliseconds
/// a frame has on a 160 Hz display, on the thread that also answers the page.
///
/// `color` is painted instead, and only while there is no page to hide it: as
/// the window opens, and in what a window made larger has added until the
/// page has drawn itself at the new size. A CSS color; the theme's own when
/// it is null.
inline void page_is_the_window(void* window, void* page, const char* color) {
    if (window == nullptr || page == nullptr) {
        return;
    }
    auto* const behind = new webkit_detail::Behind;
    behind->window     = GTK_WIDGET(window);
    behind->page       = GTK_WIDGET(page);
    GtkStyleContext* const style = gtk_widget_get_style_context(behind->window);
    if (color == nullptr || gdk_rgba_parse(&behind->color, color) == FALSE) {
        if (gtk_style_context_lookup_color(style, "theme_bg_color", &behind->color) == FALSE) {
            behind->color = GdkRGBA{1.0, 1.0, 1.0, 1.0};
        }
    }
    // The background alone. A window that draws its own title bar and shadow,
    // as one on GNOME does, goes on drawing them.
    GtkCssProvider* const none = gtk_css_provider_new();
    gtk_css_provider_load_from_data(none, "window { background: none; }", -1, nullptr);
    gtk_style_context_add_provider(style, GTK_STYLE_PROVIDER(none), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(none);

    g_signal_connect(behind->page, "draw", G_CALLBACK(webkit_detail::paint_behind), behind);
    g_signal_connect(behind->page, "load-changed", G_CALLBACK(webkit_detail::on_page_load), behind);
    g_signal_connect_after(behind->window, "size-allocate", G_CALLBACK(webkit_detail::on_window_sized), behind);
    // Kept for as long as the page is, which goes before its window or with it.
    g_object_set_data_full(G_OBJECT(behind->page), "crucible-behind", behind,
                           [](gpointer data) {
                               auto* const gone = static_cast<webkit_detail::Behind*>(data);
                               g_signal_handlers_disconnect_by_data(gone->window, gone);
                               delete gone;
                           });
}

}  // namespace crucible::gui

#endif
