/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <gtk/gtk.h>
#include <cstdio>
#include <cstdlib>
#include <memory>

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/ui/windowed_app.h"
#include "xenia/ui/windowed_app_context_gtk.h"

// XeniaDestiny: for XInitThreads (included last so Xlib's macros such as None
// and Bool do not reach the Xenia headers above).
#include <X11/Xlib.h>

extern "C" int main(int argc_pre_gtk, char** argv_pre_gtk) {
  // XeniaDestiny: make Xlib thread-safe before anything opens a display. The
  // Vulkan presenter's surface is VK_KHR_xcb_surface on GDK's own connection
  // (XGetXCBConnection of GDK's Display, window_gtk.cc), and the swapchain is
  // acquired and presented from the guest output thread (and Mesa's X11 WSI
  // threads) while GTK / cairo issue Xlib requests on the UI thread. libX11
  // shares the socket with xcb through xcb_take_socket; without XInitThreads
  // the callback that hands the socket back runs on the presenting thread
  // with no Display lock, so the request stream and the XID allocator get
  // corrupted: GDK aborts with BadIDChoice (CreatePixmap) or RenderBadPicture.
  // libX11 1.8+ (Ubuntu 24.04) does this itself at load; 1.7 (Ubuntu 22.04)
  // does not. Must be the first Xlib call of the process.
  if (!XInitThreads()) {
    std::fputs("XInitThreads failed; X11 calls are not thread-safe\n", stderr);
  }

  // Before touching anything GTK+, make sure that when running on Wayland,
  // we'll still get an X11 (Xwayland) window
  setenv("GDK_BACKEND", "x11", 1);

  // Initialize GTK+, which will handle and remove its own arguments from argv.
  // Both GTK+ and Xenia use --option=value argument format (see man
  // gtk-options), however, it's meaningless to try to parse the same argument
  // both as a GTK+ one and as a cvar. Make GTK+ options take precedence in case
  // of a name collision, as there's an alternative way of setting Xenia options
  // (the config).
  int argc_post_gtk = argc_pre_gtk;
  char** argv_post_gtk = argv_pre_gtk;
  if (!gtk_init_check(&argc_post_gtk, &argv_post_gtk)) {
    // Logging has not been initialized yet.
    std::fputs("Failed to initialize GTK+\n", stderr);
    return EXIT_FAILURE;
  }

  int result;

  {
    xe::ui::GTKWindowedAppContext app_context;

    std::unique_ptr<xe::ui::WindowedApp> app =
        xe::ui::GetWindowedAppCreator()(app_context);

    cvar::ParseLaunchArguments(argc_post_gtk, argv_post_gtk,
                               app->GetPositionalOptionsUsage(),
                               app->GetPositionalOptions());

    // Initialize logging. Needs parsed cvars.
    xe::InitializeLogging(app->GetName());

    if (app->OnInitialize()) {
      app_context.RunMainGTKLoop();
      result = EXIT_SUCCESS;
    } else {
      result = EXIT_FAILURE;
    }

    app->InvokeOnDestroy();
  }

  // Logging may still be needed in the destructors.
  xe::ShutdownLogging();

  return result;
}
