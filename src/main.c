/*
 * slapper - GStreamer-based wallpaper player for Wayland
 * 
 * This is a clean implementation that replaces mpvpaper's libmpv backend
 * with GStreamer to solve memory leak issues on Wayland/NVIDIA systems.
 */

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#ifdef __GLIBC__
#include <mcheck.h>
#endif
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include <wayland-client.h>
#include <wayland-egl.h>

#include <glad/glad.h>
#include <glad/glad_egl.h>

// GStreamer includes
#include <gst/gst.h>
#include <gst/video/video.h>
#include <gst/video/videooverlay.h>
#include <gst/gl/gl.h>

#include <cflogprinter.h>
#include "ipc.h"
#include "state.h"
#include "cache.h"
#include "cli_options.h"
#include "scaling.h"
#include "transition.h"
#include "playlist.h"
#include "process_utils.h"
#include "output_metadata.h"

#ifdef HAVE_SYSTEMD
#include <systemd/sd-daemon.h>
#endif

typedef unsigned int uint;

struct wl_state {
    struct wl_display *display;
    struct wl_compositor *compositor;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct wl_list outputs; // struct display_output::link
    char *monitor; // User selected output
    int surface_layer;
};

struct display_output {
    uint32_t wl_name;
    struct wl_output *wl_output;
    char *name;
    char *identifier;

    struct wl_state *state;
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer_surface;
    struct wl_egl_window *egl_window;
    EGLSurface *egl_surface;

    uint32_t width, height;
    uint32_t scale;

    struct wl_list link;

    struct wl_callback *frame_callback;
    bool redraw_needed;
};

// GStreamer elements
static GstElement *pipeline;
static GstBus *bus;
static char *allocated_uri = NULL;  // Track URI allocation for cleanup

// Track if we're using waylandsink for direct rendering
static bool using_waylandsink = false;

// Video texture information
static GLuint video_texture = 0;
static GLuint shader_program = 0;
static GLuint transition_shader_program = 0;  // Shader for transitions
static GLuint vao = 0, vbo = 0;
static pthread_mutex_t video_mutex = PTHREAD_MUTEX_INITIALIZER;

// Smart texture management to reduce reallocations
static struct {
    GLuint texture;
    int current_width;
    int current_height;
    gboolean initialized;
    // CHANGED 2026-07-08 - Double-buffered pixel unpack buffers for async uploads - Problem: glTexSubImage2D from client memory blocks the render thread every frame
    GLuint pbo[2];
    int pbo_index;
    gboolean pbo_disabled; // fall back to direct uploads permanently on failure
} texture_manager = {0};

// Video frame data for thread-safe texture updates
static struct {
    gboolean has_new_frame;
    gint width, height;
    gpointer data;
    gsize size;
    gint last_width, last_height; // Track dimension changes for efficient updates
    // CHANGED 2026-07-08 - Hold a mapped GstBuffer ref instead of a heap copy - Problem: g_memdup2 copied every frame (~14-33MB) on the hot path
    GstBuffer *buffer;   // non-NULL when data borrows from a mapped GStreamer buffer
    GstMapInfo map;      // valid while buffer is non-NULL
} video_frame_data = {0};

// CHANGED 2026-07-09 - Caps cache moved to file scope so shutdown can release the held ref - Problem: function-static cached_caps leaked one GstCaps ref at exit
// Only touched by the GStreamer streaming thread (buffer_probe), plus exit_cleanup after pipeline teardown.
static GstCaps *cached_caps = NULL;
// Video frames reach the appsink through glupload ! glcolorconvert ! gldownload
static bool gl_convert = false;
static gboolean cached_is_rgba = FALSE;
static gint cached_width = 0, cached_height = 0;

static void release_cached_caps(void) {
    if (cached_caps) {
        gst_caps_unref(cached_caps);
        cached_caps = NULL;
    }
    cached_is_rgba = FALSE;
    cached_width = 0;
    cached_height = 0;
}

// CHANGED 2026-07-08 - Single ownership-aware release point for the current frame - Problem: five call sites freed frame data with g_free; buffer-backed frames need unmap+unref instead
// Caller must hold video_mutex.
static void release_video_frame_locked(void) {
    if (video_frame_data.buffer) {
        gst_buffer_unmap(video_frame_data.buffer, &video_frame_data.map);
        gst_buffer_unref(video_frame_data.buffer);
        video_frame_data.buffer = NULL;
    } else if (video_frame_data.data) {
        g_free(video_frame_data.data);
    }
    video_frame_data.data = NULL;
    video_frame_data.has_new_frame = FALSE;
}

static struct wl_state *global_state = NULL;

// Frame rate limiting for GPU optimization
static struct timespec last_render_time = {0};
static long long target_frame_time_ns = 33333333; // Default ~30 FPS (1/30 * 1e9)
static int frame_rate_cap = 30; // Default 30 FPS
static int frames_skipped = 0; // Track skipped frames for adaptive skipping
static char *video_path;
static char *gst_options = "";
static float panscan_value = 1.0f;  // Default to full size (no scaling)
static bool stretch_mode = false;  // Stretch to fill without maintaining aspect ratio
static bool fill_mode = false;       // Fill screen maintaining aspect ratio (crops excess)
static bool scaling_mode_explicit = false;
static bool is_image_mode = false;   // True if displaying static image vs video
static gint64 gif_loop_start_us = 0; // Monotonic time the current GIF loop iteration started
// CHANGED 2026-07-20 - Snapshot GIF-ness and expose a shutdown flag to the events thread - Problem:
// the GStreamer events thread runs with cancellation disabled, so exit_cleanup's pthread_cancel never
// stops it. It must not read video_path (freed by exit_cleanup) or sleep/seek against a pipeline being
// torn down. video_is_gif is set once at startup (video changes restart the process, so it never goes
// stale); shutting_down tells the events thread to stop touching the pipeline.
static bool video_is_gif = false;    // True when the wallpaper is a GIF playing via the video pipeline
static volatile sig_atomic_t shutting_down = 0;
static bool image_frame_captured = false;  // True once image frame is decoded

// State management for systemd service
static char *state_file_path = NULL;
static bool systemd_mode = false;
static bool save_state_on_exit = true;
static bool restore_flag = false;
static bool save_state_flag = false;
static pthread_mutex_t state_mutex = PTHREAD_MUTEX_INITIALIZER;

// Global storage for restore position (FIXED: was static inside function)
static double restore_position = 0.0;
static bool restore_paused = false;

// Whether IPC currently holds a pause contribution in halt_info.is_paused.
// IPC pause/resume are idempotent: repeated pause commands must not stack
// extra increments that would each require their own resume.
// Written only from the main loop (execute_ipc_commands and
// reload_image_pipeline); the auto-pause and pauselist threads adjust
// halt_info.is_paused for their own holds but never touch this flag.
static bool ipc_paused = false;

// Cache configuration
static size_t cache_size_mb = DEFAULT_CACHE_SIZE_MB;

// Transition effects (types and parameters in transition.h)
// CHANGED 2026-11-19 - Track resolved parameters and wait for the incoming frame - Problem: the outgoing image used the incoming image's geometry and the clock ran during decode
typedef struct {
    transition_type_t type;
    bool active;
    bool enabled;
    bool waiting_for_frame;      // Clock starts when the incoming image reaches its texture
    float duration;
    float progress;              // Raw 0..1, before easing
    GLuint old_texture;
    int old_width, old_height;
    float angle_deg;             // Configured wipe/wave direction
    float pos_x, pos_y;          // Configured grow/outer origin
    transition_params_t params;  // Resolved for the active transition
    struct timespec start_time;
} transition_state_t;

static transition_state_t transition_state = {
    .type = TRANSITION_NONE,
    .duration = 0.5f,
    .angle_deg = 45.0f,
    .pos_x = 0.5f,
    .pos_y = 0.5f,
};

// Full-screen quad for the transition pass (positions only)
static GLuint transition_vao = 0, transition_vbo = 0;

static EGLConfig egl_config;
static EGLDisplay *egl_display;
static EGLContext *egl_context;

static int wakeup_pipe[2];

// State management
static struct {
    char **pauselist;
    char **stoplist;

    int argc;
    char **argv_copy;
    char *save_info;

    bool auto_pause;
    bool auto_stop;

    int is_paused;
    bool frame_ready;
    bool stop_render_loop;

} halt_info = {NULL, NULL, 0, NULL, NULL, 0, 0, 0, 0, 0};

static pthread_t threads[5] = {0};

static uint SLIDESHOW_TIME = 0;
// Slideshow playlist loaded from a directory or playlist file (main thread only)
static char **slideshow_entries = NULL;
static size_t slideshow_count = 0, slideshow_index = 0;
static struct timespec slideshow_next = {0};
static bool SHOW_OUTPUTS = false;
static int VERBOSE = 0;
static char *ipc_socket_path = NULL;

// Forward declarations
static void exit_cleanup();
static void exit_slapper(int reason);
static void handle_signal(int signum);
static void render(struct display_output *output);
static void stop_slapper(bool keep_position);
static gboolean bus_callback(GstBus *bus, GstMessage *msg, gpointer data);
static void *handle_gst_events(void *);
static void init_texture_manager();
static void cleanup_texture_manager();
static GLuint get_texture_for_dimensions(int width, int height);
static GLuint create_shader_program();
static GLuint create_transition_shader_program();
static bool is_image_file(const char *path);
static bool is_gif_file(const char *path);
static bool is_static_image_path(const char *path);
static bool should_use_transition(const char *new_path);
static void start_transition(const char *new_path);
static void update_transition(void);
static void render_transition(struct display_output *output);
static void complete_transition(void);
static void cancel_transition(void);
static void init_image_pipeline(void);
static bool reload_image_pipeline(const char *new_path);
static bool change_static_image(const char *path, int reply_fd);
static void slideshow_schedule(void);
static bool decode_image_to_rgba(const char *resolved_path, unsigned char **data_out,
                                 int *width_out, int *height_out);
static void save_current_state(void);
static int restore_from_state(const char *path);
static void notify_systemd_ready(void);
static void notify_systemd_stopping(void);
static bool is_all_outputs_selector(const char *monitor);

// Cleanup function
static void exit_cleanup() {

    // Tell the events thread to stop sleeping/seeking against the pipeline.
    // It cannot be cancelled (it runs with cancellation disabled), so it must
    // observe this flag before we free video_path and unref the pipeline.
    shutting_down = 1;

    // Notify systemd that we're stopping
    notify_systemd_stopping();

    // CRITICAL: Save state BEFORE GStreamer shutdown to avoid race conditions
    if (save_state_on_exit) {
        save_current_state();
    }

    // Shutdown IPC server first
    if (ipc_socket_path) {
        ipc_shutdown();
    }

    // Give GStreamer a chance to finish
    halt_info.stop_render_loop = 1;
    for (int trys=10; halt_info.stop_render_loop && trys > 0; trys--) {
        usleep(10000);
    }
    // If render loop failed to stop it's self
    if (halt_info.stop_render_loop && VERBOSE)
        cflp_warning("Failed to quit GStreamer");

    // Cancel all threads
    for (uint i=0; threads[i] != 0; i++) {
        if (pthread_self() != threads[i])
            pthread_cancel(threads[i]);
    }

    // CHANGED 2026-11-20 - Cancel the transition before tearing down the texture manager - Problem: cancelling while waiting for the incoming frame hands the outgoing texture back to the manager, which leaked it once the manager was already cleaned up
    cancel_transition();

    // Clean up texture manager
    cleanup_texture_manager();

    // Clean up image cache
    cache_shutdown();
    playlist_free(slideshow_entries, slideshow_count);
    slideshow_entries = NULL;
    slideshow_count = 0;

    // Clean up transition resources
    if (transition_shader_program != 0) {
        glDeleteProgram(transition_shader_program);
        transition_shader_program = 0;
    }
    
    if (pipeline) {
        // More graceful GStreamer shutdown sequence
        if (VERBOSE)
            cflp_info("Starting graceful GStreamer shutdown...");
            
        // Remove bus watch to prevent callbacks during shutdown
        if (bus) {
            gst_bus_remove_watch(bus);
            gst_object_unref(bus);
            bus = NULL;
        }
        
        // Gradual state transition for clean shutdown
        gst_element_set_state(pipeline, GST_STATE_PAUSED);
        usleep(100000); // Give it time to pause
        
        gst_element_set_state(pipeline, GST_STATE_READY);
        usleep(100000); // Give it time to clean up resources
        
        gst_element_set_state(pipeline, GST_STATE_NULL);
        usleep(200000); // Give it time to fully shut down
        
        // Now unref the pipeline
        gst_object_unref(pipeline);
        pipeline = NULL;
        
        if (VERBOSE)
            cflp_info("GStreamer shutdown completed");
    }
    
    // Clean up allocated URI
    if (allocated_uri) {
        free(allocated_uri);
        allocated_uri = NULL;
    }

    if (egl_context)
        eglDestroyContext(egl_display, egl_context);
    
    // Free allocated memory
    if (gst_options && strlen(gst_options) > 0)
        free((void*)gst_options);
    
    if (video_path)
        free(video_path);
    
        
    if (halt_info.save_info)
        free(halt_info.save_info);
    
    // Free argv copy
    if (halt_info.argv_copy) {
        for (int i = 0; i < halt_info.argc; i++) {
            if (halt_info.argv_copy[i])
                free(halt_info.argv_copy[i]);
        }
        free(halt_info.argv_copy);
    }
    
    // Free watch lists
    if (halt_info.pauselist) {
        for (int i = 0; halt_info.pauselist[i] != NULL; i++) {
            free(halt_info.pauselist[i]);
        }
        free(halt_info.pauselist);
    }
    
    if (halt_info.stoplist) {
        for (int i = 0; halt_info.stoplist[i] != NULL; i++) {
            free(halt_info.stoplist[i]);
        }
        free(halt_info.stoplist);
    }
    
    // Clean up video frame data
    pthread_mutex_lock(&video_mutex);
    // CHANGED 2026-07-08 - Ownership-aware release (unmap/unref or g_free) - Problem: frame may be a mapped GstBuffer now
    release_video_frame_locked();
    pthread_mutex_unlock(&video_mutex);

    // CHANGED 2026-07-09 - Release cached caps ref (safe here: pipeline is torn down, probe can no longer fire) - Problem: cached_caps leaked one GstCaps ref at exit
    release_cached_caps();
    
    // Clean up OpenGL resources
    if (video_texture != 0) {
        glDeleteTextures(1, &video_texture);
        video_texture = 0;
    }
    if (vao != 0) {
        glDeleteVertexArrays(1, &vao);
        vao = 0;
    }
    if (vbo != 0) {
        glDeleteBuffers(1, &vbo);
        vbo = 0;
    }
    if (shader_program != 0) {
        glDeleteProgram(shader_program);
        shader_program = 0;
    }
    if (transition_vao != 0) {
        glDeleteVertexArrays(1, &transition_vao);
        transition_vao = 0;
    }
    if (transition_vbo != 0) {
        glDeleteBuffers(1, &transition_vbo);
        transition_vbo = 0;
    }

    // Free IPC socket path
    if (ipc_socket_path) {
        free(ipc_socket_path);
        ipc_socket_path = NULL;
    }
}

// Initialize smart texture manager
static void init_texture_manager() {
    glGenTextures(1, &texture_manager.texture);
    texture_manager.current_width = 0;
    texture_manager.current_height = 0;
    texture_manager.initialized = FALSE;
    
    if (VERBOSE)
        cflp_info("Initialized smart texture manager");
}

// Clean up texture manager
static void cleanup_texture_manager() {
    if (texture_manager.initialized) {
        glDeleteTextures(1, &texture_manager.texture);
        texture_manager.texture = 0;
        texture_manager.initialized = FALSE;
        if (VERBOSE)
            cflp_info("Cleaned up texture manager");
    }
    // CHANGED 2026-07-08 - Delete upload PBOs - Problem: new GL objects need cleanup
    if (texture_manager.pbo[0] != 0) {
        glDeleteBuffers(2, texture_manager.pbo);
        texture_manager.pbo[0] = 0;
        texture_manager.pbo[1] = 0;
    }
}

// Get texture for current dimensions with smart allocation
static GLuint get_texture_for_dimensions(int width, int height) {
    if (!texture_manager.initialized) {
        // First-time initialization
        glBindTexture(GL_TEXTURE_2D, texture_manager.texture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 
                     0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);
        
        texture_manager.current_width = width;
        texture_manager.current_height = height;
        texture_manager.initialized = TRUE;
        
        if (VERBOSE)
            cflp_info("Texture initialized for dimensions: %dx%d", width, height);
        
        return texture_manager.texture;
    }
    
    // Check if we need to reallocate
    if (texture_manager.current_width != width || texture_manager.current_height != height) {
        glBindTexture(GL_TEXTURE_2D, texture_manager.texture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 
                     0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glBindTexture(GL_TEXTURE_2D, 0);
        
        texture_manager.current_width = width;
        texture_manager.current_height = height;
        
        if (VERBOSE)
            cflp_info("Texture reallocated for new dimensions: %dx%d", width, height);
    }
    
    return texture_manager.texture;
}

// CHANGED 2026-07-08 - Upload via ping-ponged PBOs so the driver DMAs frame N-1 while we write frame N - Problem: synchronous client-memory uploads stalled rendering
// Must be called with a current EGL context; binds and restores its own GL state.
static void upload_frame_to_texture(GLuint texture, const void *data, gsize size, int width, int height) {
    glBindTexture(GL_TEXTURE_2D, texture);

    if (!texture_manager.pbo_disabled) {
        if (texture_manager.pbo[0] == 0) {
            // CHANGED 2026-07-09 - Gate PBO path to NVIDIA - Problem: on Mesa/Intel UMA the direct upload path is already efficient and the PBO round-trip measurably regressed throughput (4K60 on UHD 620: 1872 rendered of 3792 captured)
            const char *gl_vendor = (const char *)glGetString(GL_VENDOR);
            if (!gl_vendor || !strstr(gl_vendor, "NVIDIA")) {
                texture_manager.pbo_disabled = TRUE;
                if (VERBOSE)
                    cflp_info("GL vendor '%s': using direct texture uploads (PBO path is NVIDIA-only)",
                              gl_vendor ? gl_vendor : "unknown");
            } else {
                while (glGetError() != GL_NO_ERROR); // clear stale errors
                glGenBuffers(2, texture_manager.pbo);
                if (texture_manager.pbo[0] == 0 || glGetError() != GL_NO_ERROR) {
                    texture_manager.pbo_disabled = TRUE;
                    cflp_warning("PBO creation failed, using direct texture uploads");
                } else if (VERBOSE) {
                    cflp_info("Using double-buffered PBO texture uploads");
                }
            }
        }
        if (!texture_manager.pbo_disabled) {
            texture_manager.pbo_index ^= 1;
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, texture_manager.pbo[texture_manager.pbo_index]);
            // Orphan the buffer so mapping never syncs against in-flight DMA
            glBufferData(GL_PIXEL_UNPACK_BUFFER, size, NULL, GL_STREAM_DRAW);
            void *dst = glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, size,
                                         GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
            if (dst) {
                memcpy(dst, data, size);
                // CHANGED 2026-07-09 - Check glUnmapBuffer result - Problem: GL_FALSE means the buffer store was lost and its contents are undefined; uploading from it would display corruption
                if (glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER) == GL_TRUE) {
                    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height,
                                    GL_RGBA, GL_UNSIGNED_BYTE, NULL);
                    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
                    glBindTexture(GL_TEXTURE_2D, 0);
                    return;
                }
                // Buffer store lost (rare, e.g. after a mode switch); upload
                // this frame directly from client memory instead
                if (VERBOSE)
                    cflp_warning("glUnmapBuffer reported lost buffer store, uploading frame directly");
            } else {
                texture_manager.pbo_disabled = TRUE;
                cflp_warning("PBO map failed, falling back to direct texture uploads");
            }
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        }
    }

    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height,
                    GL_RGBA, GL_UNSIGNED_BYTE, data);
    glBindTexture(GL_TEXTURE_2D, 0);
}

static void exit_slapper(int reason) {
    if (VERBOSE)
        cflp_info("Exiting slapper");
    exit_cleanup();
    exit(reason);
}

// CHANGED 2025-12-25 - Implemented SIGHUP reload functionality - Problem: Need config reload without restarting process
// CHANGED 2026-07-20 - Signal handler only records the signal - Problem: handle_signal called
// save_current_state/exit_cleanup directly from signal context. Neither is async-signal-safe
// (file I/O, usleep, pthread_cancel, g_object_unref of the pipeline), and the handler can run
// on any thread: production coredumps show the main thread and a GStreamer streaming thread
// both inside exit_cleanup, double-freeing the pipeline (SEGV). SIGTERM during startup crashed
// or hung half of local test runs. The main poll() loop, which wakes on EINTR when a signal
// is delivered, calls process_pending_signal() to do the shutdown from normal context.
static volatile sig_atomic_t pending_signal = 0;

static void handle_signal(int signum) {
    pending_signal = signum;
}

// CHANGED 2026-09-30 - Deferred stop/exit requests from worker threads
// stoplist/auto-stop monitors and the GStreamer bus error path used to call
// stop_slapper()/exit_slapper() directly from their threads; exit_cleanup()
// tears down the pipeline, EGL context and video_path while the main loop is
// still rendering and dispatching, racing it into use-after-free crashes.
// Worker threads now only record the request and wake the main poll loop,
// which performs the teardown from its own context - the same pattern as
// pending_signal above.
#define STOP_REQ_NONE       0
#define STOP_REQ_RESTART    1  // stop_slapper(): save state, exec gslapper-holder
#define STOP_REQ_EXIT       2  // exit_slapper(EXIT_FAILURE): fatal GStreamer error
static atomic_int pending_stop_request = STOP_REQ_NONE;

// Called from worker threads only. wakeup_pipe is created before the monitor
// threads start, and single-byte pipe writes are atomic.
static void request_stop_from_thread(int request) {
    if (request == STOP_REQ_EXIT) {
        atomic_store(&pending_stop_request, STOP_REQ_EXIT);
    } else {
        int expected = STOP_REQ_NONE;
        atomic_compare_exchange_strong(&pending_stop_request, &expected, STOP_REQ_RESTART);
    }
    if (write(wakeup_pipe[1], "s", 1) == -1 && errno != EAGAIN) {
        cflp_warning("Failed to write to wakeup pipe");
    }
}

// Performs the shutdown work handle_signal used to do, from normal context.
// Called from the main loop and from init/reload wait loops.
static void process_pending_signal(void) {
    int signum = pending_signal;
    if (signum == 0)
        return;
    pending_signal = 0;

    if (signum == SIGHUP) {
        // SIGHUP means reload - save state and restart gracefully
        cflp_info("Received SIGHUP, saving state for reload...");
        save_current_state();

        // Notify systemd we're reloading (optional)
        #ifdef HAVE_SYSTEMD
        sd_notify(0, "RELOADING=1\nSTATUS=Reloading configuration");
        #endif

        // Clean exit - systemd will restart us with --restore
        exit_cleanup();
        exit(EXIT_SUCCESS);
    } else {
        // SIGINT, SIGTERM, SIGQUIT - clean exit
        if (VERBOSE)
            cflp_info("Signal %d received, exiting...", signum);

        save_current_state();
        exit_cleanup();
        exit(EXIT_SUCCESS);
    }
}

// Performs the teardown work monitor_stoplist/handle_auto_stop and the
// GStreamer bus error path requested, from main-loop context. Called from
// the main loop and from init/reload wait loops, next to
// process_pending_signal().
static void process_pending_stop(void) {
    int request = atomic_exchange(&pending_stop_request, STOP_REQ_NONE);
    if (request == STOP_REQ_NONE)
        return;

    if (request == STOP_REQ_EXIT) {
        cflp_error("Fatal GStreamer error, exiting...");
        save_current_state();
        exit_cleanup();
        exit(EXIT_FAILURE);
    }

    // STOP_REQ_RESTART
    stop_slapper(true);
}

const static struct wl_callback_listener wl_surface_frame_listener;

static GLuint create_shader_program() {
    const char *vertex_shader_source = 
        "#version 330 core\n"
        "layout (location = 0) in vec2 aPos;\n"
        "layout (location = 1) in vec2 aTexCoord;\n"
        "out vec2 TexCoord;\n"
        "void main() {\n"
        "    gl_Position = vec4(aPos, 0.0, 1.0);\n"
        "    TexCoord = aTexCoord;\n"
        "}\0";
    
    const char *fragment_shader_source = 
        "#version 330 core\n"
        "in vec2 TexCoord;\n"
        "out vec4 FragColor;\n"
        "uniform sampler2D ourTexture;\n"
        "void main() {\n"
        "    FragColor = texture(ourTexture, TexCoord);\n"
        "}\0";
    
    GLuint vertex_shader = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vertex_shader, 1, &vertex_shader_source, NULL);
    glCompileShader(vertex_shader);
    
    GLint success;
    glGetShaderiv(vertex_shader, GL_COMPILE_STATUS, &success);
    if (!success) {
        char info_log[512];
        glGetShaderInfoLog(vertex_shader, 512, NULL, info_log);
        cflp_error("Vertex shader compilation failed: %s", info_log);
        return 0;
    }
    
    GLuint fragment_shader = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(fragment_shader, 1, &fragment_shader_source, NULL);
    glCompileShader(fragment_shader);
    
    glGetShaderiv(fragment_shader, GL_COMPILE_STATUS, &success);
    if (!success) {
        char info_log[512];
        glGetShaderInfoLog(fragment_shader, 512, NULL, info_log);
        cflp_error("Fragment shader compilation failed: %s", info_log);
        glDeleteShader(vertex_shader);
        return 0;
    }
    
    GLuint program = glCreateProgram();
    glAttachShader(program, vertex_shader);
    glAttachShader(program, fragment_shader);
    glLinkProgram(program);
    
    glGetProgramiv(program, GL_LINK_STATUS, &success);
    if (!success) {
        char info_log[512];
        glGetProgramInfoLog(program, 512, NULL, info_log);
        cflp_error("Shader program linking failed: %s", info_log);
        glDeleteShader(vertex_shader);
        glDeleteShader(fragment_shader);
        glDeleteProgram(program);
        return 0;
    }
    
    glDeleteShader(vertex_shader);
    glDeleteShader(fragment_shader);
    
    return program;
}

// Create shader program for transition effects (blends two textures through a shape mask)
// CHANGED 2026-11-19 - Per-texture scaling and shape masks - Problem: both textures shared the incoming image's quad and only fade existed
static GLuint create_transition_shader_program() {
    const char *vertex_shader_source =
        "#version 330 core\n"
        "layout (location = 0) in vec2 aPos;\n"
        "out vec2 vNdc;\n"
        "void main() {\n"
        "    gl_Position = vec4(aPos, 0.0, 1.0);\n"
        "    vNdc = aPos;\n"
        "}\0";

    // Masks work in buffer pixels with the origin top-left, so circles stay round
    // on any output. u_shape values match transition_shape_t.
    const char *fragment_shader_source =
        "#version 330 core\n"
        "in vec2 vNdc;\n"
        "out vec4 FragColor;\n"
        "uniform sampler2D oldTexture;\n"
        "uniform sampler2D newTexture;\n"
        "uniform vec2 u_old_scale;\n"
        "uniform vec2 u_new_scale;\n"
        "uniform int u_shape;\n"
        "uniform float u_progress;\n"
        "uniform vec2 u_resolution;\n"
        "uniform float u_angle;\n"
        "uniform vec2 u_pos;\n"
        "uniform float u_feather;\n"
        "uniform float u_wave_amp;\n"
        "uniform float u_wave_len;\n"
        "vec4 sample_scaled(sampler2D tex, vec2 scale) {\n"
        "    vec2 uv = vec2(vNdc.x / scale.x, -vNdc.y / scale.y) * 0.5 + 0.5;\n"
        "    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0)\n"
        "        return vec4(0.0, 0.0, 0.0, 1.0);\n"
        "    return texture(tex, uv);\n"
        "}\n"
        "float shape_mask(vec2 p) {\n"
        "    float t = u_progress;\n"
        "    float f = u_feather;\n"
        "    vec2 r = u_resolution;\n"
        "    if (u_shape == 0)\n"
        "        return t;\n"
        "    if (u_shape == 1 || u_shape == 2) {\n"
        "        vec2 d = vec2(cos(u_angle), sin(u_angle));\n"
        "        float c1 = r.x * d.x, c2 = r.y * d.y, c3 = dot(r, d);\n"
        "        float lo = min(min(0.0, c1), min(c2, c3));\n"
        "        float hi = max(max(0.0, c1), max(c2, c3));\n"
        "        float a = u_shape == 2 ? u_wave_amp : 0.0;\n"
        "        float s = dot(p, d) + a * sin(dot(p, vec2(-d.y, d.x)) * 6.2831853 / u_wave_len);\n"
        "        float e = mix(lo - f - a, hi + f + a, t);\n"
        "        return 1.0 - smoothstep(e - f, e, s);\n"
        "    }\n"
        "    vec2 c = u_pos * r;\n"
        "    float far = max(max(distance(c, vec2(0.0)), distance(c, vec2(r.x, 0.0))),\n"
        "                    max(distance(c, vec2(0.0, r.y)), distance(c, r))) + f;\n"
        "    float dist = distance(p, c);\n"
        "    if (u_shape == 3) {\n"
        "        float radius = t * far;\n"
        "        return 1.0 - smoothstep(radius - f, radius, dist);\n"
        "    }\n"
        "    float radius = (1.0 - t) * far;\n"
        "    return smoothstep(radius - f, radius, dist);\n"
        "}\n"
        "void main() {\n"
        "    vec2 p = vec2(gl_FragCoord.x, u_resolution.y - gl_FragCoord.y);\n"
        "    FragColor = mix(sample_scaled(oldTexture, u_old_scale),\n"
        "                    sample_scaled(newTexture, u_new_scale), shape_mask(p));\n"
        "}\0";
    
    GLuint vertex_shader = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vertex_shader, 1, &vertex_shader_source, NULL);
    glCompileShader(vertex_shader);
    
    GLint success;
    glGetShaderiv(vertex_shader, GL_COMPILE_STATUS, &success);
    if (!success) {
        char info_log[512];
        glGetShaderInfoLog(vertex_shader, 512, NULL, info_log);
        cflp_error("Transition vertex shader compilation failed: %s", info_log);
        return 0;
    }
    
    GLuint fragment_shader = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(fragment_shader, 1, &fragment_shader_source, NULL);
    glCompileShader(fragment_shader);
    
    glGetShaderiv(fragment_shader, GL_COMPILE_STATUS, &success);
    if (!success) {
        char info_log[512];
        glGetShaderInfoLog(fragment_shader, 512, NULL, info_log);
        cflp_error("Transition fragment shader compilation failed: %s", info_log);
        glDeleteShader(vertex_shader);
        return 0;
    }
    
    GLuint program = glCreateProgram();
    glAttachShader(program, vertex_shader);
    glAttachShader(program, fragment_shader);
    glLinkProgram(program);
    
    glGetProgramiv(program, GL_LINK_STATUS, &success);
    if (!success) {
        char info_log[512];
        glGetProgramInfoLog(program, 512, NULL, info_log);
        cflp_error("Transition shader program linking failed: %s", info_log);
        glDeleteShader(vertex_shader);
        glDeleteShader(fragment_shader);
        glDeleteProgram(program);
        return 0;
    }
    
    glDeleteShader(vertex_shader);
    glDeleteShader(fragment_shader);
    
    return program;
}

// Check if transition should be used for this wallpaper change
static bool should_use_transition(const char *new_path) {
    // Only use transitions if enabled
    if (!transition_state.enabled || transition_state.type == TRANSITION_NONE) {
        return false;
    }
    
    // Only transition between static images (not videos or animated GIFs)
    if (!is_image_mode || !is_static_image_path(new_path)) {
        return false;
    }
    
    // Need a valid current texture to transition from
    pthread_mutex_lock(&video_mutex);
    bool has_current_texture = texture_manager.initialized && texture_manager.texture != 0;
    pthread_mutex_unlock(&video_mutex);
    
    if (!has_current_texture) {
        return false;
    }
    
    return true;
}

// Start a transition by capturing the current wallpaper state
// CHANGED 2026-11-19 - Finish an active transition first, resolve the shape, defer the clock - Problem: changes during a transition skipped it, and decode time ate into the transition
static void start_transition(const char *new_path) {
    // A change during a transition jumps to its end and continues from that image
    if (transition_state.active)
        complete_transition();

    if (!should_use_transition(new_path)) {
        return;
    }

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t seed = (uint32_t)now.tv_nsec ^ (uint32_t)now.tv_sec;

    pthread_mutex_lock(&video_mutex);

    // Capture the current texture with the dimensions it was uploaded at
    transition_state.old_texture = texture_manager.texture;
    transition_state.old_width = texture_manager.current_width;
    transition_state.old_height = texture_manager.current_height;

    transition_state.params = transition_resolve(transition_state.type, transition_state.angle_deg,
                                                 transition_state.pos_x, transition_state.pos_y, seed);
    transition_state.active = true;
    transition_state.waiting_for_frame = true;
    transition_state.progress = 0.0f;

    // Fresh texture for the incoming image; the old one now belongs to the transition
    glGenTextures(1, &texture_manager.texture);
    texture_manager.initialized = FALSE;  // Force re-initialization for new dimensions
    texture_manager.current_width = 0;
    texture_manager.current_height = 0;

    if (VERBOSE)
        cflp_info("Created new texture %u for transition (old: %u)",
                 texture_manager.texture, transition_state.old_texture);

    pthread_mutex_unlock(&video_mutex);

    if (VERBOSE) {
        cflp_info("Starting %s transition from %dx%d to %s",
                 transition_type_name(transition_state.type),
                 transition_state.old_width, transition_state.old_height, new_path);
    }
}

// Update transition progress each frame
static void update_transition(void) {
    if (!transition_state.active || transition_state.waiting_for_frame) {
        return;
    }

    struct timespec current_time;
    clock_gettime(CLOCK_MONOTONIC, &current_time);

    long long elapsed_ns = (current_time.tv_sec - transition_state.start_time.tv_sec) * 1000000000LL +
                          (current_time.tv_nsec - transition_state.start_time.tv_nsec);
    transition_state.progress = ((float)elapsed_ns / 1e9f) / transition_state.duration;

    if (transition_state.progress >= 1.0f) {
        transition_state.progress = 1.0f;
        complete_transition();
    }
}

// Render the transition frame (blends old and new textures through the shape mask)
static void render_transition(struct display_output *output) {
    if (!transition_state.active) {
        return;
    }

    // Make sure we have the transition shader
    if (transition_shader_program == 0) {
        transition_shader_program = create_transition_shader_program();
        if (transition_shader_program == 0) {
            cflp_error("Failed to create transition shader, canceling transition");
            cancel_transition();
            return;
        }
    }

    if (transition_state.old_texture == 0 || texture_manager.texture == 0) {
        if (VERBOSE)
            cflp_warning("Missing textures for transition, canceling");
        cancel_transition();
        return;
    }

    if (transition_vao == 0) {
        static const float quad[] = {-1.0f, -1.0f, 1.0f, -1.0f, 1.0f, 1.0f, -1.0f, 1.0f};
        glGenVertexArrays(1, &transition_vao);
        glGenBuffers(1, &transition_vbo);
        glBindVertexArray(transition_vao);
        glBindBuffer(GL_ARRAY_BUFFER, transition_vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (void*)0);
        glEnableVertexAttribArray(0);
        glBindVertexArray(0);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    }

    // Each image keeps its own geometry; until the incoming image is uploaded only
    // the outgoing one is drawn (progress stays 0)
    float old_sx, old_sy, new_sx = 1.0f, new_sy = 1.0f;
    compute_quad_scale(transition_state.old_width, transition_state.old_height,
                       output->width, output->height, panscan_value, fill_mode, stretch_mode,
                       &old_sx, &old_sy);
    if (texture_manager.current_width > 0 && texture_manager.current_height > 0) {
        compute_quad_scale(texture_manager.current_width, texture_manager.current_height,
                           output->width, output->height, panscan_value, fill_mode, stretch_mode,
                           &new_sx, &new_sy);
    }
    float progress = transition_state.waiting_for_frame ? 0.0f :
                     transition_ease(transition_state.params.shape, transition_state.progress);

    GLuint program = transition_shader_program;
    glUseProgram(program);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, transition_state.old_texture);
    glUniform1i(glGetUniformLocation(program, "oldTexture"), 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, texture_manager.texture);
    glUniform1i(glGetUniformLocation(program, "newTexture"), 1);

    glUniform2f(glGetUniformLocation(program, "u_old_scale"), old_sx, old_sy);
    glUniform2f(glGetUniformLocation(program, "u_new_scale"), new_sx, new_sy);
    glUniform1i(glGetUniformLocation(program, "u_shape"), (int)transition_state.params.shape);
    glUniform1f(glGetUniformLocation(program, "u_progress"), progress);
    glUniform2f(glGetUniformLocation(program, "u_resolution"),
                (float)(output->width * output->scale), (float)(output->height * output->scale));
    glUniform1f(glGetUniformLocation(program, "u_angle"), transition_state.params.angle_deg * (float)M_PI / 180.0f);
    glUniform2f(glGetUniformLocation(program, "u_pos"), transition_state.params.pos_x, transition_state.params.pos_y);
    glUniform1f(glGetUniformLocation(program, "u_feather"), 8.0f);
    glUniform1f(glGetUniformLocation(program, "u_wave_amp"), 24.0f);
    glUniform1f(glGetUniformLocation(program, "u_wave_len"), 160.0f);

    glBindVertexArray(transition_vao);
    glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
    glBindVertexArray(0);

    glUseProgram(0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);
}

// Complete transition - cleanup old texture
static void complete_transition(void) {
    if (!transition_state.active) {
        return;
    }

    pthread_mutex_lock(&video_mutex);

    if (transition_state.old_texture != 0) {
        glDeleteTextures(1, &transition_state.old_texture);
        transition_state.old_texture = 0;
    }

    transition_state.active = false;
    transition_state.waiting_for_frame = false;
    transition_state.progress = 1.0f;

    pthread_mutex_unlock(&video_mutex);

    if (VERBOSE) {
        cflp_info("Transition completed");
    }
}

// Cancel transition - cleanup old texture
static void cancel_transition(void) {
    if (!transition_state.active && transition_state.old_texture == 0) {
        return;  // Nothing to cancel
    }

    pthread_mutex_lock(&video_mutex);

    if (transition_state.waiting_for_frame && transition_state.old_texture != 0) {
        // CHANGED 2026-11-19 - Put the outgoing image back when the incoming one never arrived - Problem: a failed load left an empty texture and a black screen
        glDeleteTextures(1, &texture_manager.texture);
        texture_manager.texture = transition_state.old_texture;
        texture_manager.current_width = transition_state.old_width;
        texture_manager.current_height = transition_state.old_height;
        texture_manager.initialized = TRUE;
        transition_state.old_texture = 0;
    } else if (transition_state.old_texture != 0) {
        glDeleteTextures(1, &transition_state.old_texture);
        transition_state.old_texture = 0;
    }

    transition_state.active = false;
    transition_state.waiting_for_frame = false;
    transition_state.progress = 0.0f;

    pthread_mutex_unlock(&video_mutex);

    if (VERBOSE) {
        cflp_info("Transition canceled");
    }
}

// Update vertex data based on video dimensions and scaling options
static void update_vertex_data(struct display_output *output) {
    if (vao == 0 || vbo == 0) {
        if (VERBOSE)
            cflp_info("VAO/VBO not initialized yet (vao=%u, vbo=%u)", vao, vbo);
        return; // VAO/VBO not initialized yet
    }
    
    // CHANGED 2026-07-09 - Read dimensions from texture_manager (last uploaded frame), not video_frame_data - Problem: called from the render path outside video_mutex; video_frame_data belongs to the probe thread
    int vid_width = texture_manager.current_width;
    int vid_height = texture_manager.current_height;

    // Only update if we have valid video dimensions
    if (vid_width <= 0 || vid_height <= 0) {
        if (VERBOSE)
            cflp_info("Invalid video dimensions (%dx%d)", vid_width, vid_height);
        return;
    }
    
    if (VERBOSE == 2)
        cflp_info("Updating vertex data with panscan_value=%.2f", panscan_value);
    
    // CHANGED 2026-11-19 - Scale computed by compute_quad_scale - Problem: transitions need the same math for the outgoing image
    float scale_x, scale_y;
    compute_quad_scale(vid_width, vid_height, output->width, output->height, panscan_value,
                       fill_mode, stretch_mode, &scale_x, &scale_y);

    if (VERBOSE == 2) {
        const char *mode = panscan_value == -1.0f ? "Original resolution" : fill_mode ? "Fill" :
                           stretch_mode ? "Stretch" : "Panscan";
        cflp_info("%s mode: video=%dx%d, display=%dx%d, panscan=%.2f, scale_x=%.3f, scale_y=%.3f",
                 mode, vid_width, vid_height, output->width, output->height, panscan_value,
                 scale_x, scale_y);
    }
    
    // Create vertices with calculated scaling (centered)
    float vertices[] = {
        // Position (x, y)  // Texture coords (s, t)
        -scale_x, -scale_y,  0.0f, 1.0f,  // bottom-left
         scale_x, -scale_y,  1.0f, 1.0f,  // bottom-right
         scale_x,  scale_y,  1.0f, 0.0f,  // top-right
        -scale_x,  scale_y,  0.0f, 0.0f   // top-left
    };
    
    // Update vertex buffer data
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    
    GLenum error = glGetError();
    if (error != GL_NO_ERROR) {
        cflp_warning("OpenGL error in vertex update: 0x%x", error);
    }
}

static void render(struct display_output *output) {
    // If using waylandsink, we don't need EGL rendering - waylandsink handles it
    if (using_waylandsink) {
        // Just schedule the next frame callback
        output->frame_callback = wl_surface_frame(output->surface);
        wl_callback_add_listener(output->frame_callback, &wl_surface_frame_listener, output);
        output->redraw_needed = false;
        return;
    }

    // For image mode, only render once unless redraw explicitly needed or transitioning
    // CHANGED 2026-11-19 - Also render when a new image frame is waiting - Problem: after the first frame's callback fired, an image change without a transition never reached the screen
    pthread_mutex_lock(&video_mutex);
    bool image_frame_pending = video_frame_data.has_new_frame;
    pthread_mutex_unlock(&video_mutex);
    if (is_image_mode && !output->redraw_needed && !image_frame_pending && texture_manager.initialized &&
        !transition_state.active) {
        return;  // Image already rendered, no continuous updates needed
    }

    // Make sure we have a valid context
    if (!eglMakeCurrent(egl_display, output->egl_surface, output->egl_surface, egl_context)) {
        cflp_error("Failed to make output surface current");
        return;
    }

    glViewport(0, 0, output->width * output->scale, output->height * output->scale);
    
    // Clear with black background
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    // Update transition progress if active
    update_transition();

    // Frame rate limiting for GPU optimization
    struct timespec current_time;
    clock_gettime(CLOCK_MONOTONIC, &current_time);
    long long time_since_last_render = (current_time.tv_sec - last_render_time.tv_sec) * 1000000000LL + 
                                       (current_time.tv_nsec - last_render_time.tv_nsec);
    
    // Adaptive frame skipping for better performance under load
    gboolean should_render = FALSE;
    pthread_mutex_lock(&video_mutex);
    
    if (video_frame_data.has_new_frame) {
        if (VERBOSE)
            cflp_info("FOUND NEW FRAME - will render");
        should_render = TRUE; // Always render if we have a new frame
        frames_skipped = 0; // Reset skip counter when we render
    } else {
        if (VERBOSE == 2)
            cflp_info("No new frame found");
    }
    
    if (should_render) {
        if (VERBOSE == 2) {
            static int process_count = 0;
            process_count++;
            if (process_count % 100 == 0)  // Log every 100th frame
                cflp_info("Processing new video frame: %dx%d, data=%p (frame %d)", 
                         video_frame_data.width, video_frame_data.height, video_frame_data.data, process_count);
        }
        
        // Check OpenGL error before texture update
        GLenum err_before = glGetError();
        if (err_before != GL_NO_ERROR && VERBOSE)
            cflp_info("OpenGL error before texture update: 0x%x", err_before);
        
        // CHANGED 2026-07-08 - Route upload through PBO helper - Problem: direct upload stalled the render thread
        GLuint current_texture = get_texture_for_dimensions(video_frame_data.width, video_frame_data.height);
        upload_frame_to_texture(current_texture, video_frame_data.data, video_frame_data.size,
                                video_frame_data.width, video_frame_data.height);

        // CHANGED 2026-11-19 - Start the transition clock once the incoming image is in its texture - Problem: decode time ate into the transition
        if (transition_state.active && transition_state.waiting_for_frame) {
            transition_state.waiting_for_frame = false;
            transition_state.start_time = current_time;
        }
        
        // Check OpenGL error after texture update
        GLenum err_after = glGetError();
        if (err_after != GL_NO_ERROR)
            cflp_info("OpenGL error after texture update: 0x%x", err_after);
        
        // CHANGED 2026-07-08 - Release mapped buffer ref instead of freeing heap copy - Problem: hot-path frames are now borrowed from GStreamer, not owned allocations
        release_video_frame_locked();
        
        // Update last render time
        last_render_time = current_time;
        
        if (VERBOSE == 2) {
            static int texture_count = 0;
            texture_count++;
            if (texture_count % 100 == 0)  // Log every 100th frame
                cflp_info("Updated video texture %u with %dx%d frame (update %d)", texture_manager.texture, texture_manager.current_width, texture_manager.current_height, texture_count);
        }
    } else if ((texture_manager.initialized && texture_manager.texture != 0 && time_since_last_render >= target_frame_time_ns) ||
               transition_state.active) {
        // No new frame, but we should still render the existing texture at target frame rate
        // OR we're in a transition and need continuous rendering
        if (VERBOSE == 2 && !transition_state.active) {
            static int render_only_count = 0;
            render_only_count++;
            if (render_only_count % 100 == 0)
                cflp_info("Rendering existing texture (render-only %d)", render_only_count);
        }
        // Update last render time
        last_render_time = current_time;
    } else {
        if (VERBOSE == 2)
            cflp_info("No new video frame available (frame rate limited)");
    }
    // CHANGED 2026-07-09 - Unlock before transition/draw work; drawing reads texture_manager (render-thread-owned), not video_frame_data - Problem: holding video_mutex across the GL pass blocked the GStreamer streaming thread for the whole render
    pthread_mutex_unlock(&video_mutex);

    // Check if we're in a transition - render transition if active
    if (transition_state.active) {
        if (VERBOSE == 2)
            cflp_info("Rendering transition frame (progress=%.2f%s)", transition_state.progress,
                     transition_state.waiting_for_frame ? ", waiting for new image" : "");
        render_transition(output);
    }
    // Render video texture if available (normal rendering when not transitioning)
    else if (texture_manager.initialized && texture_manager.texture != 0) {
        if (VERBOSE == 2) {
            static int render_count = 0;
            render_count++;
            if (render_count % 100 == 0)  // Log every 100th frame
                cflp_info("Rendering video texture %u (render %d)", texture_manager.texture, render_count);
        }
        
        // Don't clear again - we want to see the video texture
        
        // Create shader program if needed
        if (shader_program == 0) {
            shader_program = create_shader_program();
            if (shader_program == 0) {
                cflp_error("Failed to create shader program");
                return;
            }
            if (VERBOSE)  // Keep this as it's a one-time message
                cflp_info("Created shader program %u", shader_program);
        }
        
        // Create VAO and VBO if needed
        if (vao == 0) {
            glGenVertexArrays(1, &vao);
            glGenBuffers(1, &vbo);
            
            glBindVertexArray(vao);
            glBindBuffer(GL_ARRAY_BUFFER, vbo);
            
            // Position attribute
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
            glEnableVertexAttribArray(0);
            
            // Texture coordinate attribute
            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)(2 * sizeof(float)));
            glEnableVertexAttribArray(1);
            
            glBindVertexArray(0);
            
            if (VERBOSE)  // Keep this as it's a one-time message
                cflp_info("Created VAO %u and VBO %u", vao, vbo);
        }
        
        // Update vertex data based on current video dimensions and scaling options
        update_vertex_data(output);
        
        // Use shader program
        glUseProgram(shader_program);
        
        // Bind texture from smart manager
        glActiveTexture(GL_TEXTURE0);
        // CHANGED 2026-07-09 - Read dimensions from texture_manager, not video_frame_data - Problem: this now runs outside video_mutex; texture_manager is render-thread-owned
        GLuint render_texture = get_texture_for_dimensions(texture_manager.current_width, texture_manager.current_height);
        glBindTexture(GL_TEXTURE_2D, render_texture);
        glUniform1i(glGetUniformLocation(shader_program, "ourTexture"), 0);
        
        // Draw the quad
        glBindVertexArray(vao);
        glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
        glBindVertexArray(0);
        
        // Clean up
        glUseProgram(0);
        glBindTexture(GL_TEXTURE_2D, 0);
        
        if (VERBOSE == 2) {
            static int complete_count = 0;
            complete_count++;
            if (complete_count % 100 == 0)  // Log every 100th frame
                cflp_info("Shader-based rendering complete (render %d)", complete_count);
        }
    } else {
        if (VERBOSE)
            cflp_info("No video texture available for rendering");
    }

    // Display frame first (must be done before creating frame callback)
    if (!eglSwapBuffers(egl_display, output->egl_surface))
        cflp_error("Failed to swap egl buffers");

    // Create frame callback for next frame
    // During transitions, we always want a callback to ensure continuous rendering
    // For normal rendering, we only create callback if redraw is needed
    if (transition_state.active || output->redraw_needed) {
        // Destroy any existing callback first (shouldn't happen, but be safe)
        if (output->frame_callback) {
            wl_callback_destroy(output->frame_callback);
            output->frame_callback = NULL;
        }
        
        output->frame_callback = wl_surface_frame(output->surface);
        wl_callback_add_listener(output->frame_callback, &wl_surface_frame_listener, output);
        
        // During transitions, keep redraw_needed true to ensure continuous rendering
        if (transition_state.active) {
            output->redraw_needed = true;
        } else {
            output->redraw_needed = false;
        }
        
        // Commit the surface to make the new buffer visible and trigger frame callback
        // This is critical for transitions - without commit, the compositor won't display
        // the frame or send the frame callback, breaking the render loop
        wl_surface_commit(output->surface);
        
        // Flush Wayland connection to send frame request immediately
        // This ensures the compositor receives the callback request right away
        if (global_state && global_state->display) {
            wl_display_flush(global_state->display);
        }
    } else {
        // No callback needed - clear any existing one
        if (output->frame_callback) {
            wl_callback_destroy(output->frame_callback);
            output->frame_callback = NULL;
        }
        output->redraw_needed = false;
    }
    
}

static void frame_handle_done(void *data, struct wl_callback *callback, uint32_t frame_time) {
    (void)frame_time;
    struct display_output *output = data;
    wl_callback_destroy(callback);

    // Display is ready for new frame
    output->frame_callback = NULL;

    // Reset deadman switch timer
    halt_info.frame_ready = 1;


    // Always render if transition is active or redraw is needed
    // During transitions, this creates a continuous render loop:
    // render() -> frame_callback -> frame_handle_done() -> render() -> ...
    if (transition_state.active || output->redraw_needed) {
        if (VERBOSE == 2)
            cflp_info("%s frame callback: rendering next frame", output->name);
        render(output);
    }
}

const static struct wl_callback_listener wl_surface_frame_listener = {
    .done = frame_handle_done,
};

// Save current state (maps to existing global variables)
// CRITICAL: Must be called BEFORE GStreamer pipeline shutdown to avoid race conditions
static void save_current_state(void) {
    if (!save_state_on_exit || !video_path) return;
    
    // CRITICAL: Acquire mutex to protect against concurrent access
    pthread_mutex_lock(&state_mutex);
    
    struct wallpaper_state state = {0};
    
    // Map existing globals to state structure (read while holding mutex)
    // Note: These globals may be modified by other threads, but we read them atomically here
    state.path = video_path;
    state.is_image = is_image_mode;
    
    // FIXED: Check if gst_options is heap-allocated (not empty string literal)
    if (gst_options && strlen(gst_options) > 0) {
        state.options = gst_options;
    } else {
        state.options = "";
    }
    
    // Get output name from first configured output
    char *current_output = NULL;
    if (global_state && is_all_outputs_selector(global_state->monitor)) {
        state.output = global_state->monitor;
    } else if (global_state && !wl_list_empty(&global_state->outputs)) {
        struct display_output *output;
        wl_list_for_each(output, &global_state->outputs, link) {
            if (output->name) {
                state.output = output->name;
                current_output = output->name;
                break;
            }
        }
    }
    
    // Get video position if playing video
    // CRITICAL: Check pipeline is valid and not shutting down
    if (!is_image_mode && pipeline) {
        GstState gst_state, pending;
        gst_element_get_state(pipeline, &gst_state, &pending, 0);
        
        // Only query position if pipeline is in valid state (not NULL/READY)
        if (gst_state > GST_STATE_READY) {
            gint64 pos_ns = 0;
            if (gst_element_query_position(pipeline, GST_FORMAT_TIME, &pos_ns)) {
                state.position = (double)pos_ns / GST_SECOND;
            }
            state.paused = (gst_state == GST_STATE_PAUSED);
        } else {
            // Pipeline shutting down, use last known position or 0
            state.position = 0.0;
            state.paused = false;
        }
    }
    
    // Use output-specific state file path if output is known
    char *state_path = state_file_path;
    if (!state_path && current_output) {
        state_path = get_state_file_path(current_output);
        if (!state_path) {
            cflp_warning("Failed to get state file path for output %s", current_output);
            pthread_mutex_unlock(&state_mutex);
            return;
        }
    } else if (!state_path) {
        state_path = get_state_file_path(NULL);
        if (!state_path) {
            cflp_warning("Failed to get default state file path");
            pthread_mutex_unlock(&state_mutex);
            return;
        }
    }
    
    // Save to file
    int retry_count = 0;
    int save_result = -1;
    while (retry_count < 3 && save_result != 0) {
        save_result = save_state_file(state_path, &state);
        if (save_result != 0) {
            retry_count++;
            if (retry_count < 3) {
                usleep(100000); // Wait 100ms before retry
            }
        }
    }
    
    if (save_result == 0) {
        if (VERBOSE)
            cflp_info("State saved successfully to %s", state_path);
    } else {
        cflp_error("Failed to save state after %d attempts", retry_count);
    }
    
    // Free state_path if we allocated it
    if (state_path != state_file_path) {
        free(state_path);
    }
    
    pthread_mutex_unlock(&state_mutex);
}

// Restore state (sets existing globals)
static int restore_from_state(const char *path) {
    char *state_path = NULL;
    const char *loaded_path = path;
    if (!path) {
        // Try to get output-specific state file first; wildcard restore uses default state.txt.
        if (global_state && global_state->monitor && !is_all_outputs_selector(global_state->monitor)) {
            state_path = get_state_file_path(global_state->monitor);
        }
        // Fall back to default if output-specific not found
        if (!state_path) {
            state_path = get_state_file_path(NULL);
        }
        if (!state_path) {
            cflp_error("Failed to determine state file path");
            return -1;
        }
        path = state_path;
        loaded_path = path;
    }
    
    struct wallpaper_state state = {0};
    if (load_state_file(path, &state) != 0) {
        cflp_warning("No state file found or failed to load: %s", path);
        if (state_path) free(state_path);
        return -1;
    }
    
    // Map state back to existing globals
    if (state.path) {
        if (video_path) free(video_path);
        video_path = strdup(state.path);
        is_image_mode = state.is_image;
        
        if (state.options && strlen(state.options) > 0) {
            // FIXED: Check if gst_options is heap-allocated before freeing
            if (gst_options && strlen(gst_options) > 0) {
                // Only free if it's not the empty string literal
                // Check by comparing pointer to known empty string (safe check)
                char empty_str[] = "";
                if (gst_options != empty_str) {
                    free(gst_options);
                }
            }
            gst_options = strdup(state.options);
        } else {
            // If no options in state, set to empty string literal (codebase default)
            if (gst_options && strlen(gst_options) > 0) {
                free(gst_options);
            }
            gst_options = "";
        }
        
        // Set output if specified
        if (state.output && global_state) {
            pthread_mutex_lock(&state_mutex);
            if (global_state->monitor) free(global_state->monitor);
            global_state->monitor = strdup(state.output);
            pthread_mutex_unlock(&state_mutex);
        } else if (global_state && !global_state->monitor) {
            global_state->monitor = strdup("*");
        }
        
        // FIXED: Store restore position in global (not static inside function)
        if (!state.is_image) {
            pthread_mutex_lock(&state_mutex);
            restore_position = state.position;
            restore_paused = state.paused;
            pthread_mutex_unlock(&state_mutex);
        }
    }
    
    free_wallpaper_state(&state);
    
    if (VERBOSE)
        cflp_info("State restored successfully from %s", loaded_path);

    // Free state_path if we allocated it
    if (state_path) {
        free(state_path);
    }
    return 0;
}

static bool is_all_outputs_selector(const char *monitor) {
    return monitor &&
           (strcmp(monitor, "*") == 0 ||
            strcmp(monitor, "ALL") == 0 ||
            strcmp(monitor, "All") == 0 ||
            strcmp(monitor, "all") == 0);
}

// Systemd readiness notification
static void notify_systemd_ready(void) {
#ifdef HAVE_SYSTEMD
    if (systemd_mode) {
        sd_notify(0, "READY=1\nSTATUS=Wallpapers loaded and playing");
        if (VERBOSE)
            cflp_info("Notified systemd: READY");
    }
#endif
}

static void notify_systemd_stopping(void) {
#ifdef HAVE_SYSTEMD
    if (systemd_mode) {
        sd_notify(0, "STOPPING=1\nSTATUS=Shutting down");
    }
#endif
}

static void stop_slapper(bool keep_position) {

    // Save video position to arg -Z
    char save_info[64] = "0 0"; // Default position
    
    // CHANGED 2026-11-08 - Only carry the position over when restarting the same video - Problem:
    // IPC change restarts with a different file, which then started at the old video's position
    // (masked until now by the issue #40 seek that sent playback back to 0 shortly after)
    if (pipeline && keep_position) {
        gint64 position = 0;
        // Query the current position from GStreamer
        if (gst_element_query_position(pipeline, GST_FORMAT_TIME, &position)) {
            // Convert nanoseconds to seconds for easier handling
            gint64 seconds = position / GST_SECOND;
            gint64 playlist_pos = 0; // For now, we don't track playlist position
            
            // Format as "seconds playlist_position"
            snprintf(save_info, sizeof(save_info), "%" G_GINT64_FORMAT " %" G_GINT64_FORMAT, seconds, playlist_pos);
            
            if (VERBOSE) {
                cflp_info("Saving position: %s seconds, playlist pos: %" G_GINT64_FORMAT, 
                         save_info, playlist_pos);
            }
        } else {
            cflp_warning("Failed to query current position");
        }
    }

    char **new_argv = calloc(halt_info.argc + 3, sizeof(char *)); // Plus 3 for adding in -Z
    if (!new_argv) {
        cflp_error("Failed to allocate new argv");
        exit(EXIT_FAILURE);
    }

    uint i = 0;
    for (i=0; i < halt_info.argc; i++) {
        new_argv[i] = strdup(halt_info.argv_copy[i]);
        if (!new_argv[i]) {
            cflp_error("Failed to allocate argv[%d]", i);
            exit(EXIT_FAILURE);
        }
    }
    new_argv[i] = strdup("-Z");
    new_argv[i+1] = strdup(save_info);
    new_argv[i+2] = NULL;
    if (!new_argv[i] || !new_argv[i+1]) {
        cflp_error("Failed to allocate argv for -Z option");
        exit(EXIT_FAILURE);
    }

    // Get executable path safely with proper null termination and bounds checking
    char exe_path[PATH_MAX];
    if (executable_path(exe_path, sizeof(exe_path)) < 0) {
        cflp_error("Failed to read executable path: %s", strerror(errno));
        exit(EXIT_FAILURE);
    }

    char *last_slash = strrchr(exe_path, '/');
    if (!last_slash) {
        cflp_error("Invalid executable path (no directory separator): %s", exe_path);
        exit(EXIT_FAILURE);
    }

    char holder_path[PATH_MAX];
    size_t dir_len = (size_t)(last_slash - exe_path) + 1;
    const char *holder_name = "gslapper-holder";
    if (dir_len + strlen(holder_name) >= sizeof(holder_path)) {
        cflp_error("Executable path too long");
        exit(EXIT_FAILURE);
    }
    memcpy(holder_path, exe_path, dir_len);
    strcpy(holder_path + dir_len, holder_name);

    save_current_state();

    exit_cleanup();

    execv(holder_path, new_argv);

    cflp_error("Failed to exec gslapper-holder at %s: %s", holder_path, strerror(errno));
    exit(EXIT_FAILURE);
}

// Thread helpers
static void pthread_sleep(uint time) {
    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
    sleep(time);
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
}
static void pthread_usleep(uint time) {
    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
    usleep(time);
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
}

// Process monitoring
static char *check_watch_list(char **list) {

    for (uint i=0; list[i] != NULL; i++) {
        // Stop if program is open
        if (process_is_running(list[i]))
            return list[i];
    }
    return NULL;
}

static void *monitor_pauselist(void *_) {
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
    bool list_paused = 0;

    while (halt_info.pauselist) {

        char *app = check_watch_list(halt_info.pauselist);
        if (app && !list_paused && !halt_info.is_paused) {
            if (VERBOSE)
                cflp_info("Pausing for %s", app);
            // For GStreamer, we pause the pipeline
            if (pipeline)
                gst_element_set_state(pipeline, GST_STATE_PAUSED);
            list_paused = 1;
            halt_info.is_paused += 1;
        } else if (!app && list_paused) {
            list_paused = 0;
            if (halt_info.is_paused)
                halt_info.is_paused -= 1;
            // CHANGED 2026-02-21 04:30 - Resume pipeline when pauselist condition clears - Problem: playback could stay paused indefinitely after watched process exits
            if (!halt_info.is_paused && pipeline)
                gst_element_set_state(pipeline, GST_STATE_PLAYING);
        }

        pthread_sleep(1);
    }
    pthread_exit(NULL);
}

static void *monitor_stoplist(void *_) {
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);

    while (halt_info.stoplist) {

        char *app = check_watch_list(halt_info.stoplist);
        if (app) {
            if (VERBOSE)
                cflp_info("Stopping for %s", app);
            // CHANGED 2026-09-30 - Request stop instead of tearing down here - Problem:
            // exit_cleanup() frees the pipeline/EGL/video_path this main loop is using;
            // teardown must happen on the main thread (see process_pending_stop())
            request_stop_from_thread(STOP_REQ_RESTART);
        }

        pthread_sleep(1);
    }
    pthread_exit(NULL);
}

static void *handle_auto_pause(void *_) {
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);

    while (halt_info.auto_pause) {
        // CHANGED 2026-11-19 - Skip the deadman for static images - Problem: images stop requesting frame callbacks after their first draw, so the wallpaper looked hidden and a slideshow paused for good
        if (is_image_mode) {
            pthread_sleep(2);
            continue;
        }

        // Set deadman switch timer
        halt_info.frame_ready = 0;
        pthread_sleep(2);
        if (!halt_info.frame_ready && !halt_info.is_paused) {
            if (VERBOSE)
                cflp_info("Pausing because clappie is hidden");
            // For GStreamer, we pause the pipeline
            if (pipeline)
                gst_element_set_state(pipeline, GST_STATE_PAUSED);
            halt_info.is_paused += 1;

            while (!halt_info.frame_ready) {
                pthread_usleep(10000);
            }
            if (halt_info.is_paused)
                halt_info.is_paused -= 1;
            // CHANGED 2026-02-21 04:30 - Resume pipeline after auto-pause hidden state clears - Problem: wallpaper could remain frozen after becoming visible again
            if (!halt_info.is_paused && pipeline)
                gst_element_set_state(pipeline, GST_STATE_PLAYING);
        }
    }
    pthread_exit(NULL);
}

static void *handle_auto_stop(void *_) {
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);

    while (halt_info.auto_stop) {
        // CHANGED 2026-11-19 - Skip the deadman for static images - Problem: images stop requesting frame callbacks after their first draw, so a visible image was stopped and restarted
        if (is_image_mode) {
            pthread_sleep(2);
            continue;
        }

        // Set deadman switch timer
        halt_info.frame_ready = 0;
        pthread_sleep(2);
        if (!halt_info.frame_ready) {
            if (VERBOSE)
                cflp_info("Stopping because clappie is hidden");
            // CHANGED 2026-09-30 - Request stop instead of tearing down here - Problem:
            // exit_cleanup() frees the pipeline/EGL/video_path this main loop is using;
            // teardown must happen on the main thread (see process_pending_stop())
            request_stop_from_thread(STOP_REQ_RESTART);
        }
    }
    pthread_exit(NULL);
}

// GStreamer event handling
static GstPadProbeReturn buffer_probe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data) {
    GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER(info);
    // CHANGED 2026-07-08 - Cache negotiated caps, re-parse only on renegotiation; retain mapped buffer ref instead of g_memdup2 copy; shrink mutex hold to the pointer swap - Problem: per-frame caps query/strcmp, full-frame malloc+memcpy+free, and long mutex hold contended with render()

    if (!buffer)
        return GST_PAD_PROBE_OK;

    if (VERBOSE == 2)
        cflp_info("appsink callback triggered with buffer");

    GstCaps *caps = gst_pad_get_current_caps(pad);
    if (!caps)
        return GST_PAD_PROBE_OK;

    if (caps != cached_caps) {
        GstStructure *structure = gst_caps_get_structure(caps, 0);
        const gchar *format = gst_structure_get_string(structure, "format");
        cached_is_rgba = (format && strcmp(format, "RGBA") == 0);
        cached_width = 0;
        cached_height = 0;
        if (cached_is_rgba) {
            gst_structure_get_int(structure, "width", &cached_width);
            gst_structure_get_int(structure, "height", &cached_height);
            if (VERBOSE == 2)
                cflp_info("Caps negotiated: RGBA %dx%d", cached_width, cached_height);
        } else if (VERBOSE == 2) {
            cflp_info("Frame format is %s, not RGBA", format ? format : "unknown");
        }
        if (cached_caps)
            gst_caps_unref(cached_caps);
        cached_caps = caps; // keep this query's ref as the cache
    } else {
        gst_caps_unref(caps);
    }

    if (cached_is_rgba && cached_width > 0 && cached_height > 0) {
        // Retain and map the buffer for the render thread; no copy
        GstMapInfo map;
        if (gst_buffer_map(buffer, &map, GST_MAP_READ)) {
            gst_buffer_ref(buffer);

            pthread_mutex_lock(&video_mutex);
            release_video_frame_locked();
            video_frame_data.buffer = buffer;
            video_frame_data.map = map;
            video_frame_data.data = map.data;
            video_frame_data.size = map.size;
            video_frame_data.width = cached_width;
            video_frame_data.height = cached_height;
            video_frame_data.has_new_frame = TRUE;

            // For image mode, mark frame as captured (single frame only)
            if (is_image_mode) {
                image_frame_captured = true;
            }
            pthread_mutex_unlock(&video_mutex);

            if (VERBOSE == 2) {
                static int frame_count = 0;
                frame_count++;
                if (frame_count % 100 == 0)  // Log every 100th frame
                    cflp_info("Captured %dx%d RGBA frame for texture update (frame %d)", cached_width, cached_height, frame_count);
            }

            // Trigger render via wakeup pipe to ensure thread safety
            if (write(wakeup_pipe[1], "f", 1) == -1) {
                // If pipe write fails, try to trigger directly
                if (VERBOSE)
                    cflp_warning("Failed to write to wakeup pipe");
            }
        }
    }

    return GST_PAD_PROBE_OK;
}

static gboolean bus_callback(GstBus *bus, GstMessage *msg, gpointer data) {
    switch (GST_MESSAGE_TYPE(msg)) {
        case GST_MESSAGE_ERROR: {
            GError *err = NULL;
            gchar *debug_info = NULL;
            gst_message_parse_error(msg, &err, &debug_info);
            cflp_error("GStreamer error: %s", err->message);
            
            // Print additional debug information if available
            if (debug_info) {
                cflp_error("Debug info: %s", debug_info);
            }
            
            g_error_free(err);
            g_free(debug_info);
            // CHANGED 2026-09-30 - Request exit instead of tearing down here - Problem:
            // this callback runs on the GStreamer events thread; exit_cleanup() would
            // free the pipeline/EGL the main loop is using (see process_pending_stop())
            request_stop_from_thread(STOP_REQ_EXIT);
            break;
        }
        case GST_MESSAGE_EOS:
            if (VERBOSE)
                cflp_info("End of stream reached - fallback loop method");
            // Fallback: if we get EOS instead of SEGMENT_DONE, still loop
            // CHANGED 2026-07-20 - GIFs loop via plain flush seeks - Problem: avdemux_gif mishandles
            // non-flushing segment seeks; after the first loop every buffer arrives late, sync stops
            // throttling, and the GIF plays at decode speed (~700 loops in 20s observed)
            if (pipeline && !shutting_down) {
                GstSeekFlags eos_loop_flags = video_is_gif
                    ? GST_SEEK_FLAG_FLUSH
                    : (GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_SEGMENT);
                if (!gst_element_seek_simple(pipeline, GST_FORMAT_TIME, eos_loop_flags, 0)) {
                    cflp_warning("EOS fallback seek failed");
                }
            }
            break;
        case GST_MESSAGE_SEGMENT_DONE:
            if (VERBOSE)
                cflp_info("Segment done - seamless loop restart");
            // CHANGED 2025-09-07 - Use segment-based seamless looping per GStreamer best practices
            // Problem: EOS-based seeking causes playback gaps, segment seeks provide seamless transitions
            // CHANGED 2026-07-20 - GIFs loop with a delayed flushing segment seek - Problem: avdemux_gif
            // mishandles non-flushing segment seeks: after the first loop every buffer arrives late, sync
            // stops throttling, and the GIF plays at decode speed (~700 loops in 20s observed). The flush
            // resets running time so frame delays are honored each loop. SEGMENT_DONE is posted when the
            // decoder finishes the segment, which for short GIFs is well before the sink has displayed the
            // queued frames, so wait out the remaining display time before flushing or the loop runs fast.
            // Regular videos keep the gapless non-flush seek; avdemux_gif also never posts EOS with
            // playbin3, so EOS-based looping is not an option.
            if (pipeline && video_is_gif) {
                gint64 duration = 0;
                if (gst_element_query_duration(pipeline, GST_FORMAT_TIME, &duration) && duration > 0) {
                    gint64 remaining_us = duration / 1000 - (g_get_monotonic_time() - gif_loop_start_us);
                    if (remaining_us > 30 * G_USEC_PER_SEC)
                        remaining_us = 0;
                    // Sleep in short chunks so shutdown is not held up and the
                    // pipeline is never touched after exit_cleanup starts
                    while (remaining_us > 0 && !shutting_down) {
                        gint64 chunk = remaining_us < 50000 ? remaining_us : 50000;
                        g_usleep(chunk);
                        remaining_us -= chunk;
                    }
                }
                if (shutting_down)
                    break;
                gif_loop_start_us = g_get_monotonic_time();
                if (!gst_element_seek_simple(pipeline, GST_FORMAT_TIME,
                                           GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_SEGMENT, 0)) {
                    cflp_warning("GIF loop seek failed");
                }
            } else if (pipeline && !shutting_down) {
                if (!gst_element_seek_simple(pipeline, GST_FORMAT_TIME,
                                           GST_SEEK_FLAG_SEGMENT, 0)) {
                    cflp_warning("Segment seek failed for seamless loop");
                    // Fallback to regular seek
                    gst_element_seek_simple(pipeline, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH, 0);
                }
            }
            break;
        case GST_MESSAGE_STATE_CHANGED: {
            GstState old_state, new_state, pending_state;
            gst_message_parse_state_changed(msg, &old_state, &new_state, &pending_state);
            if (GST_MESSAGE_SRC(msg) == GST_OBJECT(pipeline)) {
                if (new_state == GST_STATE_PLAYING) {
                    if (VERBOSE)
                        cflp_success("GStreamer pipeline is playing");
                    // CHANGED 2026-11-08 - Moved position restore and segment loop setup into
                    // init_gst() - Problem: this runs on every transition to PLAYING (resume after
                    // auto-pause re-seeked to the restore position), and the non-flushing seek to 0
                    // queued a restart behind the frames already playing (issue #40)
                    // Notify systemd that we're ready
                    notify_systemd_ready();
                }
            }
            break;
        }
        default:
            break;
    }
    return TRUE;
}

static void *handle_gst_events(void *_) {
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);

    while (true) {
        // Handle GStreamer messages
        // CHANGED 2026-09-30 - Stop touching the bus once shutdown starts - Problem:
        // with teardown deferred to the main thread, exit_cleanup unrefs the bus
        // while this thread is still popping from it (use-after-free window)
        if (bus && !shutting_down) {
            GstMessage *msg = gst_bus_timed_pop_filtered(bus, 10000, GST_MESSAGE_ANY);
            
            if (msg) {
                bus_callback(bus, msg, NULL);
                gst_message_unref(msg);
            }
        }

        pthread_usleep(10000);
    }

    pthread_exit(NULL);
}

// IPC command execution (called from main loop)
static void execute_ipc_commands(void) {
    ipc_drain_wakeup();

    ipc_command_t *cmd;
    while ((cmd = ipc_dequeue_command()) != NULL) {
        // Parse command name and argument
        char *cmd_name = cmd->cmd_line;
        char *arg = strchr(cmd_name, ' ');
        if (arg) {
            *arg = '\0';
            arg++;
            while (*arg == ' ') arg++;  // Trim leading spaces
        }

        // Dispatch commands
        if (strcmp(cmd_name, "pause") == 0) {
            // CHANGED 2026-11-19 - Images pause logically - Problem: an image shown from the cache has no pipeline, so pause failed with "no pipeline" and a slideshow could not be paused
            if (is_image_mode) {
                if (!ipc_paused) {
                    ipc_paused = true;
                    halt_info.is_paused++;
                }
                ipc_send_response(cmd->client_fd, "OK\n");
            } else if (!pipeline) {
                ipc_send_response(cmd->client_fd, "ERROR: no pipeline\n");
            } else if (ipc_paused) {
                // Already paused through IPC; repeating the command is a no-op
                ipc_send_response(cmd->client_fd, "OK\n");
            } else {
                GstStateChangeReturn ret = gst_element_set_state(pipeline, GST_STATE_PAUSED);
                if (ret == GST_STATE_CHANGE_FAILURE) {
                    ipc_send_response(cmd->client_fd, "ERROR: failed to pause\n");
                } else {
                    // Wait for async state change to complete
                    if (ret == GST_STATE_CHANGE_ASYNC) {
                        GstStateChangeReturn wait_ret = gst_element_get_state(pipeline, NULL, NULL, 5 * GST_SECOND);
                        if (wait_ret == GST_STATE_CHANGE_FAILURE) {
                            ipc_send_response(cmd->client_fd, "ERROR: failed to pause\n");
                        } else {
                            halt_info.is_paused++;
                            ipc_paused = true;
                            ipc_send_response(cmd->client_fd, "OK\n");
                        }
                    } else {
                        halt_info.is_paused++;
                        ipc_paused = true;
                        ipc_send_response(cmd->client_fd, "OK\n");
                    }
                }
            }
        }
        else if (strcmp(cmd_name, "resume") == 0) {
            if (is_image_mode) {
                if (ipc_paused) {
                    ipc_paused = false;
                    if (halt_info.is_paused > 0) halt_info.is_paused--;
                }
                ipc_send_response(cmd->client_fd, "OK\n");
            } else if (!pipeline) {
                ipc_send_response(cmd->client_fd, "ERROR: no pipeline\n");
            } else if (!ipc_paused) {
                // IPC holds no pause contribution; do not release pauses owned
                // by auto-pause or the pauselist monitor
                ipc_send_response(cmd->client_fd, "OK\n");
            } else {
                GstStateChangeReturn ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
                if (ret == GST_STATE_CHANGE_FAILURE) {
                    ipc_send_response(cmd->client_fd, "ERROR: failed to resume\n");
                } else {
                    // Wait for async state change to complete
                    if (ret == GST_STATE_CHANGE_ASYNC) {
                        GstStateChangeReturn wait_ret = gst_element_get_state(pipeline, NULL, NULL, 5 * GST_SECOND);
                        if (wait_ret == GST_STATE_CHANGE_FAILURE) {
                            ipc_send_response(cmd->client_fd, "ERROR: failed to resume\n");
                        } else {
                            if (halt_info.is_paused > 0) halt_info.is_paused--;
                            ipc_paused = false;
                            ipc_send_response(cmd->client_fd, "OK\n");
                        }
                    } else {
                        if (halt_info.is_paused > 0) halt_info.is_paused--;
                        ipc_paused = false;
                        ipc_send_response(cmd->client_fd, "OK\n");
                    }
                }
            }
        }
        else if (strcmp(cmd_name, "query") == 0) {
            char response[512];
            const char *state = (halt_info.is_paused > 0) ? "paused" : "playing";
            const char *mode = is_image_mode ? "image" : "video";
            const char *path = video_path ? video_path : "unknown";
            snprintf(response, sizeof(response), "STATUS: %s %s %s\n", state, mode, path);
            ipc_send_response(cmd->client_fd, response);
        }
        else if (strcmp(cmd_name, "change") == 0) {
            if (!arg || strlen(arg) == 0) {
                ipc_send_response(cmd->client_fd, "ERROR: missing path argument\n");
            } else if (strlen(arg) >= PATH_MAX) {
                ipc_send_response(cmd->client_fd, "ERROR: path too long\n");
            } else {
                // Validate path exists and is accessible
                if (access(arg, R_OK) != 0) {
                    char errmsg[256];
                    snprintf(errmsg, sizeof(errmsg), "ERROR: file not accessible: %s\n", strerror(errno));
                    ipc_send_response(cmd->client_fd, errmsg);
                } else {
                    // CHANGED 2026-11-19 - Image changes go through change_static_image, shared with the slideshow - Problem: slideshow advances need the same transition logic and replies
                    if (is_image_mode && is_static_image_path(arg)) {
                        change_static_image(arg, cmd->client_fd);
                        if (slideshow_count > 1)
                            slideshow_schedule();
                    } else if (halt_info.argv_copy && halt_info.argc > 0) {
                        // For videos or when auto-stop enabled, update path and restart
                        free(halt_info.argv_copy[halt_info.argc - 1]);
                        halt_info.argv_copy[halt_info.argc - 1] = strdup(arg);
                        if (!halt_info.argv_copy[halt_info.argc - 1]) {
                            ipc_send_response(cmd->client_fd, "ERROR: failed to allocate memory\n");
                        } else {
                            // Preserve IPC socket path in argv if set
                            // (stop_slapper will restart with same args)
                            ipc_send_response(cmd->client_fd, "OK\n");
                            // Close write side to ensure response is flushed
                            shutdown(cmd->client_fd, SHUT_WR);
                            usleep(50000);  // Delay to ensure response is sent before restart
                            // New file, so it starts from the beginning
                            stop_slapper(false);
                        }
                    } else {
                        ipc_send_response(cmd->client_fd, "ERROR: cannot update path (use --auto-stop for video changes)\n");
                    }
                }
            }
        }
        else if (strcmp(cmd_name, "layer") == 0) {
            if (!arg || arg[0] == '\0') {
                ipc_send_response(cmd->client_fd, "ERROR: missing layer argument\n");
            } else {
                // CHANGED 2026-02-21 04:00 - Guard dynamic layer switching on protocol support - Problem: avoid protocol errors on compositors exposing only layer-shell v1
                uint32_t layer_shell_version = global_state->layer_shell
                    ? wl_proxy_get_version((struct wl_proxy *)global_state->layer_shell)
                    : 0;
                if (layer_shell_version < 2) {
                    ipc_send_response(cmd->client_fd, "ERROR: compositor does not support dynamic layer switching\n");
                } else {
                    uint32_t layer = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
                    bool valid = false;
                    if (strcasecmp(arg, "background") == 0) {
                        layer = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
                        valid = true;
                    } else if (strcasecmp(arg, "bottom") == 0) {
                        layer = ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM;
                        valid = true;
                    } else if (strcasecmp(arg, "top") == 0) {
                        layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
                        valid = true;
                    } else if (strcasecmp(arg, "overlay") == 0) {
                        layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
                        valid = true;
                    } else {
                        ipc_send_response(cmd->client_fd, "ERROR: invalid layer (use background, bottom, top, overlay)\n");
                    }

                    if (valid) {
                        global_state->surface_layer = layer;
                        struct display_output *output;
                        wl_list_for_each(output, &global_state->outputs, link) {
                            if (output->layer_surface) {
                                zwlr_layer_surface_v1_set_layer(output->layer_surface, layer);
                                wl_surface_commit(output->surface);
                            }
                        }
                        ipc_send_response(cmd->client_fd, "OK\n");
                    }
                }
            }
        }
        else if (strcmp(cmd_name, "stop") == 0 || strcmp(cmd_name, "quit") == 0) {
            ipc_send_response(cmd->client_fd, "OK\n");
            // Close write side to ensure response is flushed
            shutdown(cmd->client_fd, SHUT_WR);
            usleep(50000);  // Delay to ensure response is sent before exit
            exit_slapper(EXIT_SUCCESS);
        }
        else if (strcmp(cmd_name, "save-state") == 0) {
            // CHANGED 2026-07-08 - Expose documented state save over IPC - Problem: docs advertised save-state but the IPC dispatcher did not handle it
            // CHANGED 2026-07-09 - Report when saving is disabled - Problem: with --no-save-state, save_current_state() silently no-ops and the OK response was a lie
            if (!save_state_on_exit) {
                ipc_send_response(cmd->client_fd, "ERROR: state saving disabled (--no-save-state)\n");
            } else {
                save_current_state();
                ipc_send_response(cmd->client_fd, "OK: state saved\n");
            }
        }
        // CHANGED 2026-11-19 - Removed stub preload/unload/list handlers - Problem: they matched first, so unload never reached the cache and preload claimed success without doing anything
        else if (strcmp(cmd_name, "set-transition") == 0) {
            if (!arg || strlen(arg) == 0) {
                ipc_send_response(cmd->client_fd, "ERROR: missing transition type argument\n");
            } else {
                // CHANGED 2026-11-19 - Accept every transition name; fade/none replies unchanged - Problem: only fade existed
                transition_type_t type;
                if (!transition_type_from_name(arg, &type)) {
                    ipc_send_response(cmd->client_fd, "ERROR: unknown transition type\n");
                } else if (type == TRANSITION_NONE) {
                    transition_state.type = TRANSITION_NONE;
                    transition_state.enabled = false;
                    cancel_transition();  // Cancel any active transition
                    ipc_send_response(cmd->client_fd, "OK: transitions disabled\n");
                } else {
                    transition_state.type = type;
                    transition_state.enabled = true;
                    char response[64];
                    snprintf(response, sizeof(response), "OK: %s transitions enabled\n", arg);
                    ipc_send_response(cmd->client_fd, response);
                }
            }
        }
        else if (strcmp(cmd_name, "get-transition") == 0) {
            // CHANGED 2026-11-19 - Append angle and position after the original three fields - Problem: new parameters had no query
            char response[128];
            // CHANGED 2026-11-20 - Print the angle with %g - Problem: %.0f rounded 22.5 to 22
            snprintf(response, sizeof(response), "TRANSITION: %s %s %.2f angle=%g pos=%.2f,%.2f\n",
                    transition_type_name(transition_state.type),
                    transition_state.enabled ? "enabled" : "disabled",
                    transition_state.duration, transition_state.angle_deg,
                    transition_state.pos_x, transition_state.pos_y);
            ipc_send_response(cmd->client_fd, response);
        }
        else if (strcmp(cmd_name, "set-transition-duration") == 0) {
            if (!arg || strlen(arg) == 0) {
                ipc_send_response(cmd->client_fd, "ERROR: missing duration argument\n");
            } else {
                float duration = atof(arg);
                if (duration > 0.0f && duration <= 5.0f) {
                    transition_state.duration = duration;
                    char response[64];
                    snprintf(response, sizeof(response), "OK: duration set to %.2f seconds\n", duration);
                    ipc_send_response(cmd->client_fd, response);
                } else {
                    ipc_send_response(cmd->client_fd, "ERROR: invalid duration (must be 0.0-5.0)\n");
                }
            }
        }
        else if (strcmp(cmd_name, "set-transition-angle") == 0) {
            if (!arg || !transition_parse_angle(arg, &transition_state.angle_deg)) {
                ipc_send_response(cmd->client_fd, "ERROR: invalid angle\n");
            } else {
                char response[64];
                // CHANGED 2026-11-20 - Echo the angle with %g - Problem: %.0f echoed 22.5 back as 22
                snprintf(response, sizeof(response), "OK: angle set to %g\n", transition_state.angle_deg);
                ipc_send_response(cmd->client_fd, response);
            }
        }
        else if (strcmp(cmd_name, "set-transition-pos") == 0) {
            if (!arg || !transition_parse_pos(arg, &transition_state.pos_x, &transition_state.pos_y)) {
                ipc_send_response(cmd->client_fd, "ERROR: invalid position\n");
            } else {
                char response[64];
                snprintf(response, sizeof(response), "OK: position set to %.2f,%.2f\n",
                         transition_state.pos_x, transition_state.pos_y);
                ipc_send_response(cmd->client_fd, response);
            }
        }
        // Cache commands
        else if (strcmp(cmd_name, "cache-list") == 0) {
            char response[8192];
            cache_list(response, sizeof(response));
            ipc_send_response(cmd->client_fd, response);
        }
        else if (strcmp(cmd_name, "cache-stats") == 0) {
            char response[256];
            cache_stats_str(response, sizeof(response));
            ipc_send_response(cmd->client_fd, response);
        }
        else if (strcmp(cmd_name, "unload") == 0) {
            if (!arg || strlen(arg) == 0) {
                ipc_send_response(cmd->client_fd, "ERROR: missing argument (path, 'all', or 'unused')\n");
            } else if (strcmp(arg, "all") == 0) {
                cache_clear();
                ipc_send_response(cmd->client_fd, "OK: cache cleared\n");
            } else if (strcmp(arg, "unused") == 0) {
                cache_clear_unused();
                ipc_send_response(cmd->client_fd, "OK: unused entries cleared\n");
            } else {
                cache_remove(arg);
                ipc_send_response(cmd->client_fd, "OK: removed from cache\n");
            }
        }
        // CHANGED 2026-11-19 - Decode into the cache without displaying - Problem: preload was a stub
        else if (strcmp(cmd_name, "preload") == 0) {
            char resolved[PATH_MAX];
            if (!arg || strlen(arg) == 0) {
                ipc_send_response(cmd->client_fd, "ERROR: missing path argument\n");
            } else if (access(arg, R_OK) != 0) {
                ipc_send_response(cmd->client_fd, "ERROR: file not accessible\n");
            } else if (!is_image_file(arg)) {
                ipc_send_response(cmd->client_fd, "ERROR: not a valid image file\n");
            } else if (!realpath(arg, resolved)) {
                ipc_send_response(cmd->client_fd, "ERROR: file not accessible\n");
            } else if (!cache_enabled()) {
                ipc_send_response(cmd->client_fd, "ERROR: cache disabled\n");
            } else if (cache_contains(resolved)) {
                ipc_send_response(cmd->client_fd, "OK: already cached\n");
            } else {
                unsigned char *data = NULL;
                int width = 0, height = 0;
                size_t used = 0, max_bytes = 0;
                int entries = 0;
                cache_stats(&used, &max_bytes, &entries);
                if (!decode_image_to_rgba(resolved, &data, &width, &height)) {
                    ipc_send_response(cmd->client_fd, "ERROR: failed to decode image\n");
                } else if ((size_t)width * (size_t)height * 4 > max_bytes) {
                    // cache_add would evict everything and still insert it
                    free(data);
                    ipc_send_response(cmd->client_fd, "ERROR: image exceeds cache size\n");
                } else if (!cache_add(resolved, data, width, height)) {
                    ipc_send_response(cmd->client_fd, "ERROR: failed to cache image\n");
                } else {
                    ipc_send_response(cmd->client_fd, "OK: preloaded\n");
                }
            }
        }
        else if (strcmp(cmd_name, "listactive") == 0) {
            char response[4096];
            size_t offset = 0;
            struct display_output *o;
            wl_list_for_each(o, &global_state->outputs, link) {
                if (o->layer_surface && video_path) {
                    int written = snprintf(response + offset, sizeof(response) - offset,
                                          "%s %s\n", o->name, video_path);
                    if (written > 0 && offset + written < sizeof(response)) {
                        offset += written;
                    }
                }
            }
            if (offset == 0) {
                ipc_send_response(cmd->client_fd, "No active wallpapers\n");
            } else {
                ipc_send_response(cmd->client_fd, response);
            }
        }
        else if (strcmp(cmd_name, "help") == 0) {
            const char *help_text =
                "IPC Commands:\n"
                "  pause                    Pause playback\n"
                "  resume                   Resume playback\n"
                "  query                    Get current status\n"
                "  change <path>            Change wallpaper\n"
                "  layer <name>             Set layer (background|bottom|top|overlay)\n"
                "  stop, quit               Stop gslapper\n"
                "  save-state               Save current wallpaper state\n"
                "  preload <path>           Preload image into cache\n"
                "  unload <path|all|unused> Remove from cache\n"
                "  cache-list               List cached images\n"
                "  cache-stats              Show cache statistics\n"
                "  set-transition <type>    Set transition (none|fade|left|right|top|bottom|\n"
                "                           wipe|wave|grow|center|outer|any|random)\n"
                "  get-transition           Get transition settings\n"
                "  set-transition-duration <sec>  Set duration (0.0-5.0)\n"
                "  set-transition-angle <deg>     Set wipe/wave edge direction\n"
                "  set-transition-pos <x,y|name>  Set grow/outer circle origin\n"
                "  listactive               List active outputs\n"
                "  help                     Show this help\n";
            ipc_send_response(cmd->client_fd, help_text);
        }
        else {
            ipc_send_response(cmd->client_fd, "ERROR: unknown command (try 'help')\n");
        }

        // Cleanup command
        if (cmd->client_fd >= 0)
            close(cmd->client_fd);
        free(cmd->cmd_line);
        free(cmd);
    }
}

// Show a static image, with the configured transition when one applies.
// reply_fd >= 0 receives the replies the IPC change command has always sent.
static bool change_static_image(const char *path, int reply_fd) {
    if (should_use_transition(path)) {
        start_transition(path);
        // Reply before loading so the client is not held up by the decode
        if (reply_fd >= 0)
            ipc_send_response(reply_fd, "OK: transition started\n");
        if (!reload_image_pipeline(path)) {
            cflp_warning("Failed to load %s for transition", path);
            return false;
        }
        return true;
    }
    bool loaded = reload_image_pipeline(path);
    if (reply_fd >= 0)
        ipc_send_response(reply_fd, loaded ? "OK\n" : "ERROR: failed to load image\n");
    return loaded;
}

static void slideshow_schedule(void) {
    clock_gettime(CLOCK_MONOTONIC, &slideshow_next);
    slideshow_next.tv_sec += SLIDESHOW_TIME;
}

// Advance the slideshow when its interval has passed. While paused the deadline
// keeps moving, so playback resumes with a full interval.
static void slideshow_tick(void) {
    if (slideshow_count < 2)
        return;
    if (halt_info.is_paused) {
        slideshow_schedule();
        return;
    }
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (now.tv_sec < slideshow_next.tv_sec ||
        (now.tv_sec == slideshow_next.tv_sec && now.tv_nsec < slideshow_next.tv_nsec))
        return;

    slideshow_index = (slideshow_index + 1) % slideshow_count;
    slideshow_schedule();
    if (VERBOSE)
        cflp_info("Slideshow: showing %s", slideshow_entries[slideshow_index]);
    if (!change_static_image(slideshow_entries[slideshow_index], -1))
        cflp_warning("Slideshow: failed to show %s", slideshow_entries[slideshow_index]);
}

static void init_threads() {
    uint id = 0;

    pthread_create(&threads[id], NULL, handle_gst_events, NULL);
    id++;

    // Thread for monitoring if clappie is hidden
    if (halt_info.auto_pause) {
        pthread_create(&threads[id], NULL, handle_auto_pause, NULL);
        id++;
    } else if (halt_info.auto_stop) {
        pthread_create(&threads[id], NULL, handle_auto_stop, NULL);
        id++;
    }

    // Threads for monitoring watch lists
    if (halt_info.pauselist) {
        pthread_create(&threads[id], NULL, monitor_pauselist, NULL);
        id++;
    }
    if (halt_info.stoplist) {
        pthread_create(&threads[id], NULL, monitor_stoplist, NULL);
        id++;
    }
}

// GStreamer option handling
static void set_frame_rate_cap(int fps) {
    switch (fps) {
        case 30:
            target_frame_time_ns = 33333333; // 1/30 * 1e9
            frame_rate_cap = 30;
            break;
        case 60:
            target_frame_time_ns = 16666667; // 1/60 * 1e9
            frame_rate_cap = 60;
            break;
        case 100:
            target_frame_time_ns = 10000000; // 1/100 * 1e9
            frame_rate_cap = 100;
            break;
        default:
            cflp_warning("Invalid frame rate cap %d, using 30 FPS", fps);
            target_frame_time_ns = 33333333;
            frame_rate_cap = 30;
            break;
    }
    
    if (VERBOSE)
        cflp_info("Frame rate cap set to %d FPS", frame_rate_cap);
}

// CHANGED 2026-09-24 - Parse scaling before image/video setup - Problem: the image pipeline bypasses GStreamer option setup.
static void apply_scaling_options() {
    if (strstr(gst_options, "fill") != NULL) {
        scaling_mode_explicit = true;
        fill_mode = true;
        if (VERBOSE)
            cflp_info("Fill mode enabled (crop to fill screen)");
    }

    if (strstr(gst_options, "stretch") != NULL) {
        scaling_mode_explicit = true;
        stretch_mode = true;
        if (VERBOSE)
            cflp_info("Stretch mode enabled");
    }

    if (strstr(gst_options, "original") != NULL) {
        scaling_mode_explicit = true;
        panscan_value = -1.0f;
        stretch_mode = false;
        if (VERBOSE)
            cflp_info("Original resolution mode enabled");
    }

    if (panscan_value != -1.0f && strstr(gst_options, "panscan") != NULL) {
        scaling_mode_explicit = true;
        char *panscan_str = strstr(gst_options, "panscan=");
        if (panscan_str) {
            panscan_str += 8;
            float new_panscan = atof(panscan_str);
            if (VERBOSE)
                cflp_info("Parsed panscan string '%s' -> value %.2f", panscan_str, new_panscan);
            if (new_panscan >= 0.0f && new_panscan <= 1.0f) {
                panscan_value = new_panscan;
                if (VERBOSE)
                    cflp_info("Panscan value set to: %.2f", panscan_value);
            } else {
                cflp_warning("Invalid panscan value (%.2f), using default (1.0)", new_panscan);
                panscan_value = 1.0f;
            }
        } else if (VERBOSE) {
            cflp_info("Panscan option detected without value, using default (1.0)");
        }
    }

    if (panscan_value != -1.0f && strstr(gst_options, "panscan") == NULL) {
        panscan_value = 1.0f;
        if (VERBOSE)
            cflp_info("Using default panscan value: 1.0");
    }
}

#define GST_PLAY_FLAG_NATIVE_VIDEO 0x00000040

// With the GL conversion, playbin passes the decoder's own memory (CUDA, GL, DMA-BUF) to the
// sink instead of downloading it for its software videoconvert
static gint play_flags(gint flags) {
    return gl_convert ? flags | GST_PLAY_FLAG_NATIVE_VIDEO : flags;
}

// CHANGED 2026-12-11 - Convert video frames to RGBA on the GPU - Problem: playbin's videoconvert
// copied every hardware-decoded frame (nvh264dec) back to system memory and converted it to RGBA
// on the CPU, about 8 % of a core for 1080p at 24 fps; glcolorconvert does it in a shader and only
// the RGBA result is read back. GSLAPPER_CPU_CONVERT=1 restores the old path
static GstElement *make_gl_video_sink(GstElement *app_sink) {
    const char *cpu = getenv("GSLAPPER_CPU_CONVERT");
    if (cpu && strcmp(cpu, "0") != 0)
        return NULL;
    GstElement *upload = gst_element_factory_make("glupload", NULL);
    GstElement *convert = gst_element_factory_make("glcolorconvert", NULL);
    GstElement *download = gst_element_factory_make("gldownload", NULL);
    if (!upload || !convert || !download) {
        GstElement *made[] = {upload, convert, download};
        for (size_t i = 0; i < G_N_ELEMENTS(made); i++)
            if (made[i])
                gst_object_unref(made[i]);
        if (VERBOSE)
            cflp_info("GL elements unavailable, converting video frames on the CPU");
        return NULL;
    }
    GstElement *bin = gst_bin_new("gl-video-sink");
    gst_object_ref(app_sink); // kept if linking fails
    gst_bin_add_many(GST_BIN(bin), upload, convert, download, app_sink, NULL);
    GstPad *pad = gst_element_get_static_pad(upload, "sink");
    gboolean linked = gst_element_link_many(upload, convert, download, app_sink, NULL) &&
                      gst_element_add_pad(bin, gst_ghost_pad_new("sink", pad));
    gst_object_unref(pad);
    if (!linked) {
        cflp_warning("Failed to build the GL video sink, converting video frames on the CPU");
        gst_bin_remove(GST_BIN(bin), app_sink);
        gst_object_unref(bin);
        g_object_force_floating(G_OBJECT(app_sink)); // as gst_element_factory_make returned it
        return NULL;
    }
    gst_object_unref(app_sink);
    return bin;
}

static void apply_gst_options() {
    if (VERBOSE)
        cflp_info("Applying GStreamer options: %s", gst_options);

    // Parse gst_options and apply them to the pipeline
    if (strstr(gst_options, "no-audio") != NULL || strstr(gst_options, "mute") != NULL) {
        // Disable audio by setting flags
        gint flags = play_flags(0x00000001); // GST_PLAY_FLAG_VIDEO only
        g_object_set(G_OBJECT(pipeline), "flags", flags, NULL);
    } else {
        // Enable both video and audio
        gint flags = play_flags(0x00000003); // GST_PLAY_FLAG_VIDEO | GST_PLAY_FLAG_AUDIO
        g_object_set(G_OBJECT(pipeline), "flags", flags, NULL);
    }

    // Handle loop options
    if (strstr(gst_options, "loop") != NULL || SLIDESHOW_TIME != 0) {
        // Loop is handled by seeking to beginning on EOS
        if (VERBOSE)
            cflp_info("Looping enabled");
    }

}

// Known image extensions for fast-path detection
static const char *image_extensions[] = {
    ".jpg", ".jpeg", ".png", ".webp", ".gif", NULL
};

static bool is_image_file(const char *path) {
    if (!path) return false;

    // Get file extension (find last dot)
    const char *ext = strrchr(path, '.');
    if (!ext) return false;

    // Convert to lowercase for comparison
    char ext_lower[16] = {0};
    for (int i = 0; ext[i] && i < 15; i++) {
        ext_lower[i] = (ext[i] >= 'A' && ext[i] <= 'Z') ? ext[i] + 32 : ext[i];
    }

    // Check against known image extensions
    for (int i = 0; image_extensions[i]; i++) {
        if (strcmp(ext_lower, image_extensions[i]) == 0) {
            return true;
        }
    }

    return false;
}

// CHANGED 2026-07-20 - Route GIF through gdkpixbufdec - Problem: decodebin picks decoders by matching
// typefind caps against sink pad templates, and gdkpixbufdec's template does not advertise image/gif
// even though gdk-pixbuf decodes GIF fine. No other element provides an image/gif decoder on a standard
// install, so decodebin fails with "missing a plug-in" for every GIF. Linking filesrc straight into
// gdkpixbufdec skips caps-based selection and lets gdk-pixbuf sniff the format itself. Other image
// formats keep decodebin so their dedicated decoders (pngdec, jpegdec, webpdec) stay in use.
static bool is_gif_file(const char *path) {
    if (!path) return false;

    const char *ext = strrchr(path, '.');
    if (!ext) return false;

    char ext_lower[16] = {0};
    for (int i = 0; ext[i] && i < 15; i++) {
        ext_lower[i] = (ext[i] >= 'A' && ext[i] <= 'Z') ? ext[i] + 32 : ext[i];
    }

    return strcmp(ext_lower, ".gif") == 0;
}

// CHANGED 2026-07-20 - Play GIFs through the video pipeline when possible - Problem: the image pipeline
// captures a single frame, so animated GIFs rendered as static images. A GIF video decoder (avdec_gif
// from gst-libav) lets the normal video path play them animated with seamless looping.
static bool gif_video_decoder_available(void) {
    static int cached = -1;
    if (cached == -1) {
        gst_init(NULL, NULL);
        GstCaps *gif_caps = gst_caps_new_empty_simple("image/gif");
        // DECODABLE (decoders + demuxers + parsers) matches what decodebin
        // autoplugs: gst-libav handles GIF as avdemux_gif ! avdec_gif, where
        // only the demuxer's sink pad advertises image/gif.
        GList *decoders = gst_element_factory_list_get_elements(
            GST_ELEMENT_FACTORY_TYPE_DECODABLE, GST_RANK_MARGINAL);
        GList *gif_decoders = gst_element_factory_list_filter(decoders, gif_caps, GST_PAD_SINK, FALSE);
        cached = (gif_decoders != NULL);
        gst_plugin_feature_list_free(gif_decoders);
        gst_plugin_feature_list_free(decoders);
        gst_caps_unref(gif_caps);
    }
    return cached;
}

// Whether path should display through the static image pipeline. GIFs go
// through the video pipeline when a GIF video decoder is installed; without
// one they fall back to a static first frame via gdkpixbufdec.
static bool is_static_image_path(const char *path) {
    if (!is_image_file(path)) return false;
    if (is_gif_file(path) && gif_video_decoder_available()) return false;
    return true;
}

// Callback for decodebin dynamic pad linking (image pipeline)
static void on_decodebin_pad_added(GstElement *decodebin, GstPad *pad, gpointer data) {
    GstElement *videoconvert = (GstElement *)data;
    GstPad *sink_pad = gst_element_get_static_pad(videoconvert, "sink");

    if (gst_pad_is_linked(sink_pad)) {
        gst_object_unref(sink_pad);
        return;
    }

    // Check if this is a video pad
    GstCaps *caps = gst_pad_get_current_caps(pad);
    if (!caps) caps = gst_pad_query_caps(pad, NULL);

    GstStructure *str = gst_caps_get_structure(caps, 0);
    const gchar *name = gst_structure_get_name(str);

    if (g_str_has_prefix(name, "video/")) {
        GstPadLinkReturn ret = gst_pad_link(pad, sink_pad);
        if (ret != GST_PAD_LINK_OK) {
            cflp_warning("Failed to link decodebin to videoconvert");
        }
    }

    gst_caps_unref(caps);
    gst_object_unref(sink_pad);
}

// Image pipeline initialization (for static images)
// Reload image pipeline with new path (for transitions)
// Returns true on success, false on failure
// filesrc ! (decodebin | gdkpixbufdec) ! videoconvert ! appsink (RGBA)
// Returns a new pipeline in the NULL state, or NULL after logging why.
static GstElement *create_image_decode_pipeline(const char *resolved_path, GstElement **appsink_out) {
    // CHANGED 2026-07-20 - Select GIF decoder explicitly - Problem: decodebin has no image/gif decoder path
    bool use_pixbuf_decoder = is_gif_file(resolved_path);
    if (use_pixbuf_decoder)
        cflp_warning("No GIF video decoder found (install gst-libav for animation); displaying first frame only");

    GstElement *image_pipeline = gst_pipeline_new("image-pipeline");
    GstElement *filesrc = gst_element_factory_make("filesrc", "filesrc");
    GstElement *decoder = gst_element_factory_make(
        use_pixbuf_decoder ? "gdkpixbufdec" : "decodebin", "imagedec");
    GstElement *videoconvert = gst_element_factory_make("videoconvert", "videoconvert");
    GstElement *appsink = gst_element_factory_make("appsink", "appsink");

    if (!image_pipeline || !filesrc || !decoder || !videoconvert || !appsink) {
        if (use_pixbuf_decoder && !decoder)
            cflp_error("gdkpixbufdec unavailable (install gst-plugins-good)");
        cflp_error("Failed to create image pipeline elements");
        GstElement *made[] = {filesrc, decoder, videoconvert, appsink};
        for (size_t i = 0; i < sizeof(made) / sizeof(made[0]); i++) {
            if (made[i])
                gst_object_unref(gst_object_ref_sink(made[i]));
        }
        if (image_pipeline)
            gst_object_unref(image_pipeline);
        return NULL;
    }

    g_object_set(G_OBJECT(filesrc), "location", resolved_path, NULL);

    // Configure appsink for RGBA output
    GstCaps *caps = gst_caps_from_string("video/x-raw,format=RGBA");
    g_object_set(G_OBJECT(appsink),
                 "caps", caps,
                 "emit-signals", TRUE,
                 "sync", FALSE,  // No sync needed for single frame
                 "drop", FALSE,
                 "max-buffers", 1,
                 NULL);
    gst_caps_unref(caps);

    gst_bin_add_many(GST_BIN(image_pipeline), filesrc, decoder, videoconvert, appsink, NULL);

    const char *link_error = NULL;
    if (!gst_element_link(filesrc, decoder))
        link_error = "Failed to link filesrc to image decoder";
    else if (!gst_element_link(videoconvert, appsink))
        link_error = "Failed to link videoconvert to appsink";
    // gdkpixbufdec has static pads and links directly; decodebin needs dynamic pad linking
    else if (use_pixbuf_decoder && !gst_element_link(decoder, videoconvert))
        link_error = "Failed to link gdkpixbufdec to videoconvert";
    if (link_error) {
        cflp_error("%s", link_error);
        gst_object_unref(image_pipeline);
        return NULL;
    }
    if (!use_pixbuf_decoder)
        g_signal_connect(decoder, "pad-added", G_CALLBACK(on_decodebin_pad_added), videoconvert);

    *appsink_out = appsink;
    return image_pipeline;
}

// Decode an image off-screen into a tightly packed RGBA buffer (malloc, caller frees).
// Uses its own pipeline, so the displayed frame and the global pipeline are untouched.
static bool decode_image_to_rgba(const char *resolved_path, unsigned char **data_out,
                                 int *width_out, int *height_out) {
    GstElement *appsink = NULL;
    GstElement *decode_pipeline = create_image_decode_pipeline(resolved_path, &appsink);
    if (!decode_pipeline)
        return false;

    GstSample *sample = NULL;
    if (gst_element_set_state(decode_pipeline, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE) {
        GstBus *decode_bus = gst_pipeline_get_bus(GST_PIPELINE(decode_pipeline));
        // Same 5 s budget and responsiveness as the display loaders' wait loop
        for (int waited = 0; waited < 5000; waited += 10) {
            g_signal_emit_by_name(appsink, "try-pull-sample", (GstClockTime)(10 * GST_MSECOND), &sample);
            if (sample)
                break;
            GstMessage *msg = gst_bus_pop_filtered(decode_bus, GST_MESSAGE_ERROR);
            if (msg) {
                GError *error = NULL;
                gst_message_parse_error(msg, &error, NULL);
                cflp_error("Image decode error: %s", error ? error->message : "unknown");
                if (error)
                    g_error_free(error);
                gst_message_unref(msg);
                break;
            }
            process_pending_signal();
            process_pending_stop();
        }
        gst_object_unref(decode_bus);
    }

    bool ok = false;
    if (sample) {
        GstVideoInfo info;
        GstBuffer *buffer = gst_sample_get_buffer(sample);
        GstMapInfo map;
        if (buffer && gst_video_info_from_caps(&info, gst_sample_get_caps(sample)) &&
            gst_buffer_map(buffer, &map, GST_MAP_READ)) {
            int width = GST_VIDEO_INFO_WIDTH(&info);
            int height = GST_VIDEO_INFO_HEIGHT(&info);
            size_t stride = GST_VIDEO_INFO_PLANE_STRIDE(&info, 0);
            size_t offset = GST_VIDEO_INFO_PLANE_OFFSET(&info, 0);
            size_t row = (size_t)width * 4;
            if (width > 0 && height > 0 && stride >= row &&
                map.size >= offset + stride * (size_t)(height - 1) + row) {
                unsigned char *data = malloc(row * (size_t)height);
                if (data) {
                    for (int y = 0; y < height; y++)
                        memcpy(data + row * y, map.data + offset + stride * y, row);
                    *data_out = data;
                    *width_out = width;
                    *height_out = height;
                    ok = true;
                }
            }
            gst_buffer_unmap(buffer, &map);
        }
        gst_sample_unref(sample);
    } else {
        cflp_error("Timed out or failed decoding %s", resolved_path);
    }

    gst_element_set_state(decode_pipeline, GST_STATE_NULL);
    gst_object_unref(decode_pipeline);
    return ok;
}

// A new image frame is installed: every output must draw it, not only the first
// one to render (which consumes has_new_frame)
static void request_image_redraw(void) {
    if (!global_state)
        return;
    struct display_output *output;
    wl_list_for_each(output, &global_state->outputs, link)
        output->redraw_needed = true;
}

// Tear down a failed image load. The previous image and path stay in place.
static bool fail_image_reload(GstBus *load_bus, char *previous_path) {
    free(video_path);
    video_path = previous_path;
    if (load_bus)
        gst_object_unref(load_bus);
    if (pipeline) {
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(pipeline);
        pipeline = NULL;
    }
    cancel_transition();
    return false;
}

static bool reload_image_pipeline(const char *new_path) {
    if (VERBOSE)
        cflp_info("Reloading image pipeline for: %s", new_path);

    // Track old path for cache display status update
    char old_resolved_path[PATH_MAX] = {0};
    if (video_path) {
        realpath(video_path, old_resolved_path);
    }

    // Clean up old pipeline if it exists
    if (pipeline) {
        gst_element_set_state(pipeline, GST_STATE_NULL);
        if (bus) {
            gst_bus_remove_watch(bus);
            gst_object_unref(bus);
            bus = NULL;
        }
        gst_object_unref(pipeline);
        pipeline = NULL;
    }

    // The pipeline the IPC pause applied to is gone; release the IPC hold so
    // an image change starts fresh like a video change does through its
    // process restart. Holds owned by auto-pause or the pauselist stay.
    if (ipc_paused) {
        ipc_paused = false;
        if (halt_info.is_paused > 0) halt_info.is_paused--;
    }

    // Reset image capture flag
    image_frame_captured = false;

    // CHANGED 2026-11-19 - Keep the previous path until the new image loads - Problem: a failed change left query and saved state pointing at the broken file
    char *previous_path = video_path;
    video_path = strdup(new_path);
    if (!video_path) {
        cflp_error("Failed to allocate memory for new path");
        video_path = previous_path;
        cancel_transition();
        return false;
    }

    // Update is_image_mode
    is_image_mode = is_static_image_path(new_path);

    // Build the new image pipeline inline (don't call init_image_pipeline to avoid exit on error)
    char resolved_path[PATH_MAX];
    if (realpath(new_path, resolved_path) == NULL) {
        cflp_error("Failed to resolve image path '%s': %s", new_path, strerror(errno));
        return fail_image_reload(NULL, previous_path);
    }

    // Check cache first
    cache_entry_t *cached = cache_get(resolved_path);
    if (cached) {
        // Cache hit - use cached data directly
        pthread_mutex_lock(&video_mutex);
        // CHANGED 2026-07-08 - Ownership-aware release before installing heap-owned cache copy - Problem: previous frame may be a mapped GstBuffer
        release_video_frame_locked();
        video_frame_data.data = g_memdup2(cached->data, cached->size);
        video_frame_data.size = cached->size;
        video_frame_data.width = cached->width;
        video_frame_data.height = cached->height;
        video_frame_data.has_new_frame = TRUE;
        image_frame_captured = true;
        pthread_mutex_unlock(&video_mutex);

        // CHANGED 2026-11-19 - Wake the render loop like buffer_probe does - Problem: a cache hit never triggered a render
        if (write(wakeup_pipe[1], "f", 1) == -1 && errno != EAGAIN && VERBOSE)
            cflp_warning("Failed to write to wakeup pipe");

        // Update display status
        if (old_resolved_path[0] != '\0') {
            cache_set_displayed(old_resolved_path, false);
        }
        cache_set_displayed(resolved_path, true);

        if (VERBOSE)
            cflp_success("New image loaded from cache: %dx%d", cached->width, cached->height);
        free(previous_path);
        // CHANGED 2026-11-19 - Redraw on all outputs - Problem: only the first output repainted after a change
        request_image_redraw();
        return true;
    }

    if (VERBOSE)
        cflp_info("Loading new image: %s", resolved_path);

    // CHANGED 2026-11-19 - Element construction shared with preload - Problem: three copies of the same pipeline
    GstElement *appsink = NULL;
    pipeline = create_image_decode_pipeline(resolved_path, &appsink);
    if (!pipeline) {
        return fail_image_reload(NULL, previous_path);
    }

    // Set up buffer probe on appsink
    GstPad *sink_pad = gst_element_get_static_pad(appsink, "sink");
    if (sink_pad) {
        gst_pad_add_probe(sink_pad, GST_PAD_PROBE_TYPE_BUFFER, buffer_probe, NULL, NULL);
        gst_object_unref(sink_pad);
    }

    // CHANGED 2026-11-19 - Keep the loading pipeline's bus private - Problem: the events thread popped decode errors from it, treated them as fatal and exited, and could use the bus after it was freed here
    GstBus *load_bus = gst_pipeline_get_bus(GST_PIPELINE(pipeline));

    // Start pipeline
    GstStateChangeReturn ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        cflp_error("Failed to start image pipeline");
        return fail_image_reload(load_bus, previous_path);
    }

    // Wait for the frame to be captured (with timeout)
    // Process events during wait to keep IPC responsive
    int timeout_ms = 5000;
    int waited = 0;
    while (!image_frame_captured && waited < timeout_ms) {
        // Process GStreamer bus messages (non-blocking)
        GstMessage *msg = gst_bus_pop(load_bus);
        if (msg) {
            if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
                GError *error = NULL;
                gchar *debug = NULL;
                gst_message_parse_error(msg, &error, &debug);
                cflp_error("Image decode error: %s", error->message);
                g_error_free(error);
                g_free(debug);
                gst_message_unref(msg);
                return fail_image_reload(load_bus, previous_path);
            }
            gst_message_unref(msg);
        }
        
        // Process Wayland events if available (non-blocking)
        // This keeps IPC responsive during image loading
        if (global_state && global_state->display) {
            // Try to dispatch pending events without blocking
            wl_display_dispatch_pending(global_state->display);
            // Flush to send any pending requests
            wl_display_flush(global_state->display);
        }
        
        // Handle shutdown signals arriving during the decode wait
        process_pending_signal();
        // Handle stop/exit requests from monitor threads / bus errors
        process_pending_stop();

        // Short sleep to avoid busy-waiting
        g_usleep(10000);  // 10ms - balance between responsiveness and CPU usage
        waited += 10;  // Increment by sleep duration
    }

    if (!image_frame_captured) {
        cflp_error("Timeout waiting for image frame");
        return fail_image_reload(load_bus, previous_path);
    }

    // Stop pipeline (we have the frame in texture)
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(load_bus);

    // Add to cache for instant loading next time
    if (cache_enabled() && video_frame_data.data) {
        unsigned char *cache_copy = g_memdup2(video_frame_data.data, video_frame_data.size);
        if (cache_copy) {
            // Update display status
            if (old_resolved_path[0] != '\0') {
                cache_set_displayed(old_resolved_path, false);
            }
            cache_add(resolved_path, cache_copy, video_frame_data.width, video_frame_data.height);
            cache_set_displayed(resolved_path, true);
        }
    }

    if (VERBOSE)
        cflp_success("New image loaded: %dx%d", video_frame_data.width, video_frame_data.height);

    free(previous_path);
    request_image_redraw();
    return true;
}

static void init_image_pipeline(void) {
    // Check cache first
    char resolved_path[PATH_MAX];
    if (realpath(video_path, resolved_path) == NULL) {
        cflp_error("Failed to resolve image path '%s': %s", video_path, strerror(errno));
        exit_slapper(EXIT_FAILURE);
    }

    cache_entry_t *cached = cache_get(resolved_path);
    if (cached) {
        // Cache hit - use cached data directly
        pthread_mutex_lock(&video_mutex);
        // CHANGED 2026-07-08 - Ownership-aware release before installing heap-owned cache copy - Problem: previous frame may be a mapped GstBuffer
        release_video_frame_locked();
        video_frame_data.data = g_memdup2(cached->data, cached->size);
        video_frame_data.size = cached->size;
        video_frame_data.width = cached->width;
        video_frame_data.height = cached->height;
        video_frame_data.has_new_frame = TRUE;
        image_frame_captured = true;
        pthread_mutex_unlock(&video_mutex);

        cache_set_displayed(resolved_path, true);

        if (VERBOSE)
            cflp_success("Image loaded from cache: %dx%d", cached->width, cached->height);
        return;
    }

    // Initialize GStreamer if not already done
    gst_init(NULL, NULL);

    // Build simple image pipeline: filesrc ! (decodebin | gdkpixbufdec) ! videoconvert ! appsink

    if (VERBOSE)
        cflp_info("Loading image: %s", resolved_path);

    // CHANGED 2026-11-19 - Element construction shared with preload - Problem: three copies of the same pipeline
    GstElement *appsink = NULL;
    pipeline = create_image_decode_pipeline(resolved_path, &appsink);
    if (!pipeline) {
        exit_slapper(EXIT_FAILURE);
    }

    // Set up buffer probe on appsink
    GstPad *sink_pad = gst_element_get_static_pad(appsink, "sink");
    if (sink_pad) {
        gst_pad_add_probe(sink_pad, GST_PAD_PROBE_TYPE_BUFFER, buffer_probe, NULL, NULL);
        gst_object_unref(sink_pad);
    }

    // Get bus for messages
    bus = gst_pipeline_get_bus(GST_PIPELINE(pipeline));

    // Start pipeline
    GstStateChangeReturn ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        cflp_error("Failed to start image pipeline");
        exit_slapper(EXIT_FAILURE);
    }

    // Wait for the frame to be captured (with timeout)
    int timeout_ms = 5000;
    int waited = 0;
    while (!image_frame_captured && waited < timeout_ms) {
        // Handle shutdown signals arriving during the decode wait
        process_pending_signal();

        g_usleep(10000);  // 10ms
        waited += 10;

        // Process any pending bus messages
        GstMessage *msg = gst_bus_pop(bus);
        if (msg) {
            if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
                GError *error = NULL;
                gchar *debug = NULL;
                gst_message_parse_error(msg, &error, &debug);
                cflp_error("Image decode error: %s", error->message);
                g_error_free(error);
                g_free(debug);
                gst_message_unref(msg);
                exit_slapper(EXIT_FAILURE);
            }
            gst_message_unref(msg);
        }
    }

    if (!image_frame_captured) {
        cflp_error("Timeout waiting for image frame");
        exit_slapper(EXIT_FAILURE);
    }

    // Stop pipeline (we have the frame in texture)
    gst_element_set_state(pipeline, GST_STATE_NULL);

    // CHANGED 2026-11-19 - Never publish an image pipeline's bus - Problem: reload freed it while the events thread could be popping from it; images need nothing from that thread
    gst_object_unref(bus);
    bus = NULL;

    // Add to cache for instant loading next time
    if (cache_enabled() && video_frame_data.data) {
        unsigned char *cache_copy = g_memdup2(video_frame_data.data, video_frame_data.size);
        if (cache_copy) {
            cache_add(resolved_path, cache_copy, video_frame_data.width, video_frame_data.height);
            cache_set_displayed(resolved_path, true);
        }
    }

    if (VERBOSE)
        cflp_success("Image loaded: %dx%d", video_frame_data.width, video_frame_data.height);
}

// GStreamer initialization
static void init_gst(const struct wl_state *state) {
    // Initialize GStreamer
    gst_init(NULL, NULL);

    // Create playbin element (higher-level player)
    pipeline = gst_element_factory_make("playbin", "playbin");
    if (!pipeline) {
        cflp_error("Failed to create playbin element");
        exit_slapper(EXIT_FAILURE);
    }

    // Set the URI - convert local file path to URI if needed
    char *uri = video_path;
    if (strstr(video_path, "://") == NULL) {
        // Local file, convert to absolute path first (fixes relative path issues)
        char resolved_path[PATH_MAX];
        if (realpath(video_path, resolved_path) == NULL) {
            cflp_error("Failed to resolve path '%s': %s", video_path, strerror(errno));
            exit_slapper(EXIT_FAILURE);
        }

        // Convert to file:// URI
        size_t uri_len = strlen(resolved_path) + 8;
        uri = malloc(uri_len);
        snprintf(uri, uri_len, "file://%s", resolved_path);
        allocated_uri = uri;  // Track for cleanup

        if (VERBOSE)
            cflp_info("Resolved '%s' to '%s'", video_path, resolved_path);
    }
    g_object_set(G_OBJECT(pipeline), "uri", uri, NULL);

    // Set flags for video + audio playback by default
    gint flags = 0x00000003; // GST_PLAY_FLAG_VIDEO | GST_PLAY_FLAG_AUDIO
    g_object_set(G_OBJECT(pipeline), "flags", flags, NULL);

    // Use appsink to get video frames for manual rendering
    GstElement *app_sink = gst_element_factory_make("appsink", "app-sink");
    if (app_sink) {
        // Configure appsink to output RGBA frames
        GstCaps *caps = gst_caps_from_string("video/x-raw,format=RGBA");
        g_object_set(G_OBJECT(app_sink), 
                     "caps", caps,
                     "emit-signals", TRUE,
                     "sync", TRUE,
                     "drop", TRUE,
                     "max-buffers", 1,  // Limit to 1 buffer to prevent accumulation
                     NULL);
        gst_caps_unref(caps);

        GstElement *gl_sink = make_gl_video_sink(app_sink);
        gl_convert = gl_sink != NULL;
        g_object_set(G_OBJECT(pipeline), "video-sink", gl_convert ? gl_sink : app_sink, NULL);
        g_object_set(G_OBJECT(pipeline), "flags", play_flags(flags), NULL);
        if (VERBOSE && gl_convert)
            cflp_info("Converting video frames to RGBA on the GPU");

        using_waylandsink = false;  // We'll handle rendering manually
        if (VERBOSE)
            cflp_info("Using appsink for manual texture rendering");
    } else {
        // Fallback to autovideosink
        GstElement *auto_sink = gst_element_factory_make("autovideosink", "auto-sink");
        if (auto_sink) {
            g_object_set(G_OBJECT(pipeline), "video-sink", auto_sink, NULL);
            if (VERBOSE)
                cflp_info("Using autovideosink for video output");
        } else {
            // Last resort fakesink
            GstElement *fake_sink = gst_element_factory_make("fakesink", "fake-sink");
            if (fake_sink) {
                g_object_set(G_OBJECT(fake_sink), "sync", TRUE, NULL);
                g_object_set(G_OBJECT(pipeline), "video-sink", fake_sink, NULL);
                if (VERBOSE)
                    cflp_info("Using fakesink for video output");
            }
        }
    }

    // Get bus for messages
    bus = gst_pipeline_get_bus(GST_PIPELINE(pipeline));
    gst_bus_add_watch(bus, bus_callback, NULL);

    // Apply GStreamer options
    apply_gst_options();

    // Set up buffer probe to capture video frames from appsink
    GstElement *video_sink = NULL;
    g_object_get(G_OBJECT(pipeline), "video-sink", &video_sink, NULL);
    if (video_sink && gl_convert) {
        // The probe reads RGBA frames: it goes on the appsink, behind the GL conversion
        GstElement *app = gst_bin_get_by_name(GST_BIN(video_sink), "app-sink");
        gst_object_unref(video_sink);
        video_sink = app;
    }
    if (video_sink) {
        // Get the sink pad to add the probe
        GstPad *sink_pad = gst_element_get_static_pad(video_sink, "sink");
        if (sink_pad) {
            gst_pad_add_probe(sink_pad, GST_PAD_PROBE_TYPE_BUFFER, buffer_probe, NULL, NULL);
            gst_object_unref(sink_pad);
        }
        gst_object_unref(video_sink);
    }

    // CHANGED 2026-11-08 - Preroll paused and set up looping with one flushing segment seek
    // before playing - Problem: the loop setup used to run once the bus reported PLAYING, as a
    // non-flushing seek to 0 that queued a restart behind the frames already playing (issue #40);
    // it also undid any resume position seeked to just before it
    GstStateChangeReturn ret = gst_element_set_state(pipeline, GST_STATE_PAUSED);
    
    // Handle the state change result properly
    if (ret == GST_STATE_CHANGE_FAILURE) {
        // This is a real error - the state change failed
        cflp_error("Failed to set pipeline to paused state");
        
        // Get more detailed error information
        GError *error = NULL;
        gchar *debug = NULL;
        GstMessage *msg = gst_bus_timed_pop_filtered(bus, GST_CLOCK_TIME_NONE, GST_MESSAGE_ERROR);
        
        if (msg) {
            gst_message_parse_error(msg, &error, &debug);
            cflp_error("GStreamer error: %s", error->message);
            if (debug) {
                cflp_error("Debug info: %s", debug);
            }
            g_error_free(error);
            g_free(debug);
            gst_message_unref(msg);
        }
        
        exit_slapper(EXIT_FAILURE);
    }

    // Either GST_STATE_CHANGE_ASYNC (normal) or GST_STATE_CHANGE_SUCCESS (immediate)
    if (VERBOSE) {
        if (ret == GST_STATE_CHANGE_ASYNC) {
            cflp_info("Pipeline state change in progress (async)");
        } else if (ret == GST_STATE_CHANGE_SUCCESS) {
            cflp_info("Pipeline prerolled immediately");
        }
    }
    
    // Wait for preroll so the seek below applies before any frame plays
    if (ret == GST_STATE_CHANGE_ASYNC) {
        GstStateChangeReturn wait_ret = gst_element_get_state(pipeline, NULL, NULL, 5 * GST_SECOND);
        if (wait_ret == GST_STATE_CHANGE_FAILURE) {
            cflp_error("Pipeline failed to preroll");
            cflp_error("This is often caused by missing codec support. Try:");
            cflp_error("  Arch: sudo pacman -S gst-plugins-ugly gst-libav");
            cflp_error("  Ubuntu: sudo apt install gstreamer1.0-plugins-ugly gstreamer1.0-libav");
            cflp_error("Or run with GST_DEBUG=3 for more details");
            exit_slapper(EXIT_FAILURE);
        }
    }

    // Start position: holder restart info (-Z) first, then saved state (--restore)
    gint64 start_ns = 0;
    GstSeekFlags seek_flags = GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_SEGMENT;
    bool start_paused = false;
    if (halt_info.save_info && strlen(halt_info.save_info) > 0) {
        // Parse the saved position (format: "seconds playlist_position")
        gint64 saved_seconds = 0;
        gint64 playlist_pos = 0;
        
        if (sscanf(halt_info.save_info, "%" G_GINT64_FORMAT " %" G_GINT64_FORMAT, &saved_seconds, &playlist_pos) == 2) {
            if (saved_seconds > 0)
                start_ns = saved_seconds * GST_SECOND;
        } else {
            cflp_warning("Failed to parse saved position info: %s", halt_info.save_info);
        }
    }
    if (start_ns == 0) {
        pthread_mutex_lock(&state_mutex);
        if (restore_position > 0.0) {
            start_ns = (gint64)(restore_position * GST_SECOND);
            seek_flags |= GST_SEEK_FLAG_KEY_UNIT;
            start_paused = restore_paused;
        }
        pthread_mutex_unlock(&state_mutex);
    }

    // The segment seek makes the pipeline post SEGMENT_DONE instead of EOS for seamless looping
    if (VERBOSE)
        cflp_info("Setting up seamless segment-based looping");
    if (!gst_element_seek(pipeline, 1.0, GST_FORMAT_TIME, seek_flags,
                          GST_SEEK_TYPE_SET, start_ns,
                          GST_SEEK_TYPE_NONE, GST_CLOCK_TIME_NONE)) {
        cflp_warning("Failed to initialize segment looping - falling back to EOS method");
        if (start_ns > 0)
            cflp_warning("Failed to restore position to %.2f seconds", (double)start_ns / GST_SECOND);
    } else {
        if (VERBOSE) {
            cflp_success("Segment looping initialized successfully");
            if (start_ns > 0)
                cflp_info("Restored position to %.2f seconds", (double)start_ns / GST_SECOND);
        }
    }

    if (start_paused) {
        // Stays prerolled on the restored frame. Owned like an IPC pause so query
        // reports it, resume releases it, and auto-pause leaves it alone.
        halt_info.is_paused++;
        ipc_paused = true;
        // Nothing else reports readiness while paused
        notify_systemd_ready();
        if (VERBOSE)
            cflp_info("Restored video to paused state");
    } else {
        gif_loop_start_us = g_get_monotonic_time();
        if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
            cflp_error("Failed to set pipeline to playing state");
            exit_slapper(EXIT_FAILURE);
        }
    }

    if (VERBOSE)
        cflp_info("Loaded %s", video_path);
}

// EGL initialization (copied from mpvpaper)
static void init_egl(struct wl_state *state) {
    egl_display = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, state->display, NULL);
    if (egl_display == EGL_NO_DISPLAY) {
        cflp_error("Failed to get EGL display");
        exit_slapper(EXIT_FAILURE);
    }
    if (!eglInitialize(egl_display, NULL, NULL)) {
        cflp_error("Failed to initialize EGL");
        exit_slapper(EXIT_FAILURE);
    }

    eglBindAPI(EGL_OPENGL_API);
    const EGLint win_attrib[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };

    EGLint num_config;
    if (!eglChooseConfig(egl_display, win_attrib, &egl_config, 1, &num_config)) {
        cflp_error("Failed to set EGL frame buffer config");
        exit_slapper(EXIT_FAILURE);
    }

    // Check for OpenGL compatibility for creating egl context
    // Try compatibility contexts first for immediate mode support
    static const struct { int major, minor; } gl_versions[] = {
        {3, 3}, {3, 2}, {3, 1}, {3, 0},
        {4, 6}, {4, 5}, {4, 4}, {4, 3}, {4, 2}, {4, 1}, {4, 0},
        {0, 0}
    };
    egl_context = NULL;
    for (uint i=0; gl_versions[i].major > 0; i++) {
        const EGLint ctx_attrib[] = {
            EGL_CONTEXT_MAJOR_VERSION, gl_versions[i].major,
            EGL_CONTEXT_MINOR_VERSION, gl_versions[i].minor,
            EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT,
            EGL_NONE
        };
        egl_context = eglCreateContext(egl_display, egl_config, EGL_NO_CONTEXT, ctx_attrib);
        if (egl_context) {
            if (VERBOSE)
                cflp_info("OpenGL %i.%i Compatibility EGL context created", gl_versions[i].major, gl_versions[i].minor);
            break;
        }
    }
    
    // Fallback to core context if compatibility fails
    if (!egl_context) {
        for (uint i=0; gl_versions[i].major > 0; i++) {
            const EGLint ctx_attrib[] = {
                EGL_CONTEXT_MAJOR_VERSION, gl_versions[i].major,
                EGL_CONTEXT_MINOR_VERSION, gl_versions[i].minor,
                EGL_NONE
            };
            egl_context = eglCreateContext(egl_display, egl_config, EGL_NO_CONTEXT, ctx_attrib);
            if (egl_context) {
                if (VERBOSE)
                    cflp_info("OpenGL %i.%i Core EGL context created", gl_versions[i].major, gl_versions[i].minor);
                break;
            }
        }
    }
    if (!egl_context) {
        cflp_error("Failed to create EGL context");
        exit_slapper(EXIT_FAILURE);
    }

    if (!eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, egl_context)) {
        cflp_error("Failed to make context current");
        exit_slapper(EXIT_FAILURE);
    }

    if (!gladLoadGLLoader((GLADloadproc)eglGetProcAddress)) {
        cflp_error("Failed to load OpenGL");
        exit_slapper(EXIT_FAILURE);
    }
    
    // Initialize smart texture manager
    init_texture_manager();
}

// Wayland output management (copied from mpvpaper)
static void destroy_display_output(struct display_output *output) {
    if (!output)
        return;
    wl_list_remove(&output->link);
    if (output->layer_surface != NULL)
        zwlr_layer_surface_v1_destroy(output->layer_surface);
    if (output->surface != NULL)
        wl_surface_destroy(output->surface);
    if (output->egl_surface)
        eglDestroySurface(egl_display, output->egl_surface);
    if (output->egl_window)
        wl_egl_window_destroy(output->egl_window);
    wl_output_destroy(output->wl_output);

    free(output->name);
    free(output->identifier);
    free(output);
}

static void layer_surface_configure(void *data, struct zwlr_layer_surface_v1 *surface, uint32_t serial, uint32_t width,
        uint32_t height) {

    struct display_output *output = data;
    output->width = width;
    output->height = height;
    zwlr_layer_surface_v1_ack_configure(surface, serial);
    wl_surface_set_buffer_scale(output->surface, output->scale);

    if (!output->egl_window) {
        output->egl_window = wl_egl_window_create(output->surface, output->width * output->scale,
                output->height * output->scale);
        output->egl_surface = eglCreatePlatformWindowSurface(egl_display, egl_config, output->egl_window, NULL);
        if (!output->egl_surface) {
            cflp_error("Failed to create EGL surface for %s", output->name);
            destroy_display_output(output);
            return;
        }

        if (!eglMakeCurrent(egl_display, output->egl_surface, output->egl_surface, egl_context))
            cflp_error("Failed to make output surface current");
        eglSwapInterval(egl_display, 0);

        // After making EGL_NO_SURFACE current to a context
        // Only with the Nvidia Pro drivers will set the draw buffer state to GL_NONE
        // So we are going to force GL_BACK just like Mesa's EGL implementation
        glDrawBuffer(GL_BACK);

        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);

        // Ensure new outputs get their initial render in image mode
        output->redraw_needed = true;

        // Start render loop
        render(output);
    } else {
        wl_egl_window_resize(output->egl_window, output->width * output->scale, output->height * output->scale, 0, 0);
    }
}

static void layer_surface_closed(void *data, struct zwlr_layer_surface_v1 *surface) {
    (void)surface;

    struct display_output *output = data;
    if (VERBOSE)
        cflp_info("Destroying output %s (%s)", output->name, output->identifier);
    destroy_display_output(output);
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
    .configure = layer_surface_configure,
    .closed = layer_surface_closed,
};

static void create_layer_surface(struct display_output *output) {
    output->surface = wl_compositor_create_surface(output->state->compositor);

    // Empty input region
    struct wl_region *input_region = wl_compositor_create_region(output->state->compositor);
    wl_surface_set_input_region(output->surface, input_region);
    wl_region_destroy(input_region);

    output->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        output->state->layer_shell, output->surface, output->wl_output, output->state->surface_layer, "slapper");

    zwlr_layer_surface_v1_set_size(output->layer_surface, 0, 0);
    zwlr_layer_surface_v1_set_anchor(output->layer_surface,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
    );
    zwlr_layer_surface_v1_set_exclusive_zone(output->layer_surface, -1);
    zwlr_layer_surface_v1_add_listener(output->layer_surface, &layer_surface_listener, output);
    
    // No video overlay setup needed - we'll render manually
    
    wl_surface_commit(output->surface);
}

static void output_geometry(void *data, struct wl_output *wl_output, int32_t x, int32_t y, int32_t physical_width,
        int32_t physical_height, int32_t subpixel, const char *make, const char *model, int32_t transform) {
    // NOP
}

static void output_mode(void *data, struct wl_output *wl_output, uint32_t flags, int32_t width, int32_t height,
        int32_t refresh) {
    // NOP
}

static void output_done(void *data, struct wl_output *wl_output) {
    (void)wl_output;

    struct display_output *output = data;

    bool name_ok = output_matches_monitor(output->state->monitor, output->name, output->identifier);
    const char *output_name = output->name ? output->name : "(unknown)";
    const char *output_identifier = output->identifier ? output->identifier : "(unknown)";
    if (name_ok && !output->layer_surface) {
        if (VERBOSE)
            cflp_info("Output %s (%s) selected", output_name, output_identifier);
        create_layer_surface(output);
    }
    if (!name_ok || (strcmp(output->state->monitor, "") == 0)) {
        if (SHOW_OUTPUTS)
            cflp_info("Output: %s  Identifier: %s", output_name, output_identifier);
        destroy_display_output(output);
    }
}

static void output_scale(void *data, struct wl_output *wl_output, int32_t scale) {
    struct display_output *output = data;
    output->scale = scale;
}

static void output_name(void *data, struct wl_output *wl_output, const char *name) {
    (void)wl_output;

    struct display_output *output = data;
    output->name = strdup(name);
}

static void output_description(void *data, struct wl_output *wl_output, const char *description) {
    (void)wl_output;

    struct display_output *output = data;

    output->identifier = output_identifier_from_description(description);
    if (!output->identifier) {
        cflp_warning("Failed to allocate output identifier");
    }
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
    .name = output_name,
    .description = output_description,
};

static void handle_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface,
        uint32_t version) {
    struct wl_state *state = data;
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        state->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        struct display_output *output = calloc(1, sizeof(struct display_output));
        output->scale = 1; // Default to no scaling
        output->state = state;
        output->wl_name = name;
        output->wl_output = wl_registry_bind(registry, name, &wl_output_interface, 4);
        wl_output_add_listener(output->wl_output, &output_listener, output);
        wl_list_insert(&state->outputs, &output->link);

    } else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
        // CHANGED 2026-02-21 04:00 - Negotiate layer-shell bind version up to v2 - Problem: keep compatibility with compositors that only expose v1
        uint32_t bind_version = version < 2 ? version : 2;
        state->layer_shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, bind_version);
    }
}

static void handle_global_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)registry;

    struct wl_state *state = data;
    struct display_output *output, *tmp;
    wl_list_for_each_safe(output, tmp, &state->outputs, link) {
        if (output->wl_name == name) {
            cflp_info("Destroying output %s (%s)", output->name, output->identifier);
            destroy_display_output(output);
            break;
        }
    }
}

static const struct wl_registry_listener registry_listener = {
    .global = handle_global,
    .global_remove = handle_global_remove,
};

// Command line parsing helpers
static char **get_watch_list(char *path_name) {

    FILE *file = fopen(path_name, "r");
    if (file) {
        // Dynamically realloc for each program added to list
        char app[512];
        char **list = NULL;
        uint i = 0;
        for (i=0; fscanf(file, "%511s", app) != EOF; i++) {
            list = realloc(list, (i+1) * sizeof(char *));
            if (!list) {
                cflp_error("Failed to reallocate watch list");
                exit(EXIT_FAILURE);
            }
            list[i] = strdup(app);
        }
        // Null terminate
        list = realloc(list, (i+1) * sizeof(char *));
        list[i] = NULL;

        fclose(file);
        // If any app found
        if (list[0])
            return list;
    }
    return NULL;
}

static void copy_argv(int argc, char *argv[]) {
    halt_info.argc = argc;
    halt_info.argv_copy = calloc(argc+1, sizeof(char *));
    if (!halt_info.argv_copy) {
        cflp_error("Failed to allocate argv copy");
        exit(EXIT_FAILURE);
    }

    int j = 0;
    for (int i=0; i < argc; i++) {
        if (strcmp(argv[i], "-Z") == 0) { // Remove hidden opt
            i++; // Skip optind
            halt_info.argc -= 2;
        } else {
            halt_info.argv_copy[j] = strdup(argv[i]);
            j++;
        }
    }
}

static void set_watch_lists() {
    const char *home_dir = getenv("HOME");

    char *pause_path = NULL;
    if (asprintf(&pause_path, "%s/.config/mpvpaper/pauselist", home_dir) < 0) {
        cflp_error("Failed to create file path for pauselist");
        exit(EXIT_FAILURE);
    }
    halt_info.pauselist = get_watch_list(pause_path);
    free(pause_path);

    char *stop_path = NULL;
    if (asprintf(&stop_path, "%s/.config/mpvpaper/stoplist", home_dir) < 0) {
        cflp_error("Failed to create file path for stoplist");
        exit(EXIT_FAILURE);
    }
    halt_info.stoplist = get_watch_list(stop_path);
    free(stop_path);

    if (VERBOSE && halt_info.pauselist)
        cflp_info("pauselist found and will be monitored");
    if (VERBOSE && halt_info.stoplist)
        cflp_info("stoplist found and will be monitored");
}

// Command line parsing
static void parse_command_line(int argc, char **argv, struct wl_state *state) {

    // CHANGED 2026-11-19 - Option table moved to cli_options.h - Problem: gslapper-holder kept a stale copy and misread the output name
    static struct option long_options[] = {
        GSLAPPER_LONG_OPTIONS
    };

    const char *usage =
        "Usage: slapper [options] <output> <url|path filename>\n"
        "       slapper --restore [output]\n"
        "\n"
        "Example: slapper -vs -o \"no-audio loop\" DP-2 /path/to/video\n"
        "\n"
        "Options:\n"
        "--help         -h              Displays this help message\n"
        "--help-output  -d              Displays all available outputs and quits\n"
        "--verbose      -v              Be more verbose (-vv for higher verbosity)\n"
        "--fork         -f              Forks slapper so you can close the terminal\n"
        "--auto-pause   -p              Pause playback when wallpaper is hidden (saves CPU)\n"
        "--auto-stop    -s              Stop and restart when hidden (required for video IPC changes)\n"
        "--slideshow    -n SECS         Cycle images from a directory or playlist (.m3u/.m3u8/.txt) every SECS seconds\n"
        "--layer        -l LAYER        Specifies shell surface layer to run on (background by default)\n"
        "--gst-options  -o \"OPTIONS\"    Forwards GStreamer options (Must be within quotes\"\")\n"
        "--fps-cap      -r FPS           Frame rate cap (30, 60, or 100 FPS, default: 30)\n"
        "--ipc-socket   -I PATH          Enable IPC control via Unix socket\n"
        "--transition-type TYPE          Transition effect (none, fade, left, right, top, bottom, wipe,\n"
        "                                wave, grow, center, outer, any, random; default: none)\n"
        "--transition-duration SECS      Transition duration in seconds (default: 0.5)\n"
        "--transition-angle DEG          Edge direction for wipe/wave, 0 = left to right (default: 45)\n"
        "--transition-pos POS            Circle origin for grow/outer: x,y in 0-1 or center, top-left...\n"
        "--systemd      -S              Enable systemd readiness notifications\n"
        "--restore      -R              Restore wallpaper from saved state\n"
        "--save-state                   Save current state and exit\n"
        "--state-file PATH              Use a custom state file path\n"
        "--no-save-state                Disable automatic state saving on exit\n"
        "--cache-size MB                 Image cache size in MB (default: 256, 0 to disable)\n"
        "\n"
        "Scaling modes (use with -o):\n"
        "  fill        Fill screen maintaining aspect ratio, crop excess (default for images)\n"
        "  stretch     Fill screen ignoring aspect ratio\n"
        "  original    Display at native resolution\n"
        "  panscan=X   Fit inside screen with scaling factor 0.0-1.0 (default for video)\n"
        "\n"
        "Supported formats:\n"
        "  Video: MP4, MKV, WebM, AVI, MOV, and other GStreamer-supported formats\n"
        "  Image: JPEG, PNG, WebP, GIF\n";

    char *layer_name;

    int opt;
    while ((opt = getopt_long(argc, argv, GSLAPPER_SHORT_OPTIONS, long_options, NULL)) != -1) {

        switch (opt) {
            case 'h':
                fprintf(stdout, "%s", usage);
                exit(EXIT_SUCCESS);
            case 'd':
                SHOW_OUTPUTS = true;
                state->monitor = "";
                return;
            case 'v':
                VERBOSE += 1;
                break;
            case 'f':
                if (fork() > 0)
                    exit(EXIT_SUCCESS);

                fclose(stdout);
                fclose(stderr);
                fclose(stdin);
                break;
            case 'p':
                halt_info.auto_pause = 1;

                if (halt_info.auto_stop) {
                    cflp_warning("You cannot use auto-stop and auto-pause together");
                    halt_info.auto_stop = 0;
                }
                break;
            case 's':
                halt_info.auto_stop = 1;

                if (halt_info.auto_pause) {
                    cflp_warning("You cannot use auto-pause and auto-stop together");
                    halt_info.auto_pause = 0;
                }
                break;
            case 'n': {
                // CHANGED 2026-11-20 - Parse with strtol and reject non-positive values - Problem: atoi("-5") wrapped the unsigned interval, so the slideshow silently never advanced
                char *end = NULL;
                errno = 0;
                long secs = strtol(optarg, &end, 10);
                SLIDESHOW_TIME = (errno == 0 && end != optarg && *end == '\0' && secs > 0 && secs <= UINT_MAX)
                                 ? (uint)secs : 0;
                if (SLIDESHOW_TIME == 0)
                    cflp_warning("0 or invalid time set for slideshow. Please use a positive integer");
                break;
            }
            case 'l':
                layer_name = strdup(optarg);
                if (layer_name == NULL) {
                    state->surface_layer = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
                } else if (strcasecmp(layer_name, "top") == 0) {
                    state->surface_layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
                } else if (strcasecmp(layer_name, "bottom") == 0) {
                    state->surface_layer = ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM;
                } else if (strcasecmp(layer_name, "background") == 0) {
                    state->surface_layer = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
                } else if (strcasecmp(layer_name, "overlay") == 0) {
                    state->surface_layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
                } else {
                    cflp_error("%s is not a shell surface layer. Your options are: top, bottom, background and overlay", layer_name);
                    exit(EXIT_FAILURE);
                }
                break;
            case 'o':
                gst_options = strdup(optarg);
                // Replace spaces with newlines
                for (int i=0; i < (int)strlen(gst_options); i++) {
                    if (gst_options[i] == ' ')
                        gst_options[i] = '\n';
                }
                break;
            case 'r':
                set_frame_rate_cap(atoi(optarg));
                break;
            case 'I':
                ipc_socket_path = strdup(optarg);
                break;
            case 'T':
                // CHANGED 2026-11-19 - Accept every transition name - Problem: only fade existed
                if (transition_type_from_name(optarg, &transition_state.type)) {
                    transition_state.enabled = transition_state.type != TRANSITION_NONE;
                    if (VERBOSE && transition_state.enabled)
                        cflp_info("%s transitions enabled", optarg);
                } else {
                    cflp_warning("Unknown transition type '%s', using 'none'", optarg);
                    transition_state.type = TRANSITION_NONE;
                    transition_state.enabled = false;
                }
                break;
            case 'D':
                {
                    float duration = atof(optarg);
                    if (duration > 0.0f && duration <= 5.0f) {
                        transition_state.duration = duration;
                        if (VERBOSE)
                            cflp_info("Transition duration set to %.2f seconds", duration);
                    } else {
                        cflp_warning("Invalid transition duration %.2f, using default (0.5)", duration);
                    }
                }
                break;

            case 1004: // --transition-angle
                if (!transition_parse_angle(optarg, &transition_state.angle_deg)) {
                    cflp_error("Invalid transition angle '%s' (expected degrees)", optarg);
                    exit_slapper(EXIT_FAILURE);
                }
                break;
            case 1005: // --transition-pos
                if (!transition_parse_pos(optarg, &transition_state.pos_x, &transition_state.pos_y)) {
                    cflp_error("Invalid transition position '%s' (expected x,y in 0-1 or a name like center)", optarg);
                    exit_slapper(EXIT_FAILURE);
                }
                break;

            case 'Z': // Hidden option to recover video pos after stopping
                halt_info.save_info = strdup(optarg);
                break;
            case 'S': // --systemd
                systemd_mode = true;
                break;
            case 'R': // --restore
                restore_flag = true;
                break;
            case 1000: // --save-state
                save_state_flag = true;
                break;
            case 1001: // --state-file
                state_file_path = strdup(optarg);
                break;
            case 1002: // --no-save-state
                save_state_on_exit = false;
                break;
            case 1003: // --cache-size
                {
                    int size = atoi(optarg);
                    if (size < 0) {
                        cflp_warning("Invalid cache size %d, using default %zu MB", size, cache_size_mb);
                    } else {
                        cache_size_mb = (size_t)size;
                    }
                }
                break;
        }
    }

    if (VERBOSE)
        cflp_info("Verbose Level %i enabled", VERBOSE);

    int remaining_args = argc - optind;

    if (restore_flag) {
        if (remaining_args > 2) {
            cflp_error("Too many args passed. Restore accepts optional output and optional fallback wallpaper");
            fprintf(stderr, "%s", usage);
            exit(EXIT_FAILURE);
        }
        if (remaining_args >= 1)
            state->monitor = strdup(argv[optind]);
        if (remaining_args == 2)
            video_path = strdup(argv[optind+1]);
        return;
    }

    // Need at least an output and file or playlist file for normal startup.
    if (remaining_args < 2) {
        cflp_error("Not enough args passed. Please set output and url|path filename");
        fprintf(stderr, "%s", usage);
        exit(EXIT_FAILURE);
    }

    state->monitor = strdup(argv[optind]);
    video_path = strdup(argv[optind+1]);
}

static void check_paper_processes() {
    // Check for other wallpaper process running
    const char *other_wallpapers[] = {"swaybg", "glpaper", "hyprpaper", "wpaperd", "swww-daemon"};

    for (int i=0; i < sizeof(other_wallpapers) / sizeof(other_wallpapers[0]); i++) {
        if (process_is_running(other_wallpapers[i]))
            cflp_warning("%s is running. This may block slapper from being seen.", other_wallpapers[i]);
    }
}

// Main function
int main(int argc, char **argv) {
#ifdef __GLIBC__
    // Initialize mtrace for memory leak detection
    mtrace();
#endif

    // CHANGED 2025-12-25 - Added SIGHUP handler for config reload - Problem: Need runtime config reload support
    // CHANGED 2026-07-19 - Unblock signals after registering handlers - Problem: when gSlapper is spawned by a
    // Wayland compositor (e.g. cagebreak) that uses wl_event_loop_add_signal, the compositor blocks SIGTERM
    // via sigprocmask(SIG_BLOCK) so it can deliver the signal through signalfd. That blocked mask is inherited
    // by exec'd children. signal() installs a handler but does not unblock the signal, so SIGTERM stays
    // blocked and pkill/SIGTERM from session teardown or IPC restart paths never reaches the handler.
    // gSlapper handles these signals itself via handle_signal(), so unblock them explicitly.
    signal(SIGINT, handle_signal);
    signal(SIGQUIT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGHUP, handle_signal);

    sigset_t unblock_set;
    sigemptyset(&unblock_set);
    sigaddset(&unblock_set, SIGINT);
    sigaddset(&unblock_set, SIGQUIT);
    sigaddset(&unblock_set, SIGTERM);
    sigaddset(&unblock_set, SIGHUP);
    sigprocmask(SIG_UNBLOCK, &unblock_set, NULL);

    check_paper_processes();

    struct wl_state state = {0};
    wl_list_init(&state.outputs);
    global_state = &state;
    // Set default layer to background
    state.surface_layer = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;

    parse_command_line(argc, argv, &state);

    // Initialize image cache
    cache_init(cache_size_mb);

    // Handle --save-state flag (save and exit immediately)
    if (save_state_flag) {
        if (!video_path) {
            cflp_error("--save-state requires a wallpaper to be set");
            exit(EXIT_FAILURE);
        }
        // Initialize minimal state for saving
        global_state = &state;
        save_current_state();
        exit(EXIT_SUCCESS);
    }
    
    // Handle --restore flag (restore state before initialization)
    if (restore_flag) {
        if (restore_from_state(state_file_path) == 0) {
            if (VERBOSE)
                cflp_info("State restored, continuing with restored wallpaper");
        } else {
            if (!video_path) {
                cflp_error("No state file found or restore failed, and no fallback wallpaper was provided");
                exit(EXIT_FAILURE);
            }
            if (VERBOSE)
                cflp_info("No state file found or restore failed, continuing with fallback wallpaper");
        }
    }

    apply_scaling_options();
    
    set_watch_lists();
    if (halt_info.auto_stop || halt_info.stoplist)
        copy_argv(argc, argv);

    // Create pipe for checking render_update_callback()
    if (pipe(wakeup_pipe) == -1) {
        cflp_error("Creating a self-pipe failed.");
        return EXIT_FAILURE;
    }
    fcntl(wakeup_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(wakeup_pipe[1], F_SETFD, FD_CLOEXEC);

    // Connect to Wayland compositor
    state.display = wl_display_connect(NULL);
    if (!state.display) {
        cflp_error("Unable to connect to the compositor. If your compositor is running, check or set the WAYLAND_DISPLAY environment variable.");
        return EXIT_FAILURE;
    }
    if (VERBOSE)
        cflp_success("Connected to Wayland compositor");

    // Don't start egl and gst if just displaying outputs
    if (!SHOW_OUTPUTS) {
        // CHANGED 2026-11-19 - Load the slideshow list before anything else starts - Problem: -n was a stub
        if (SLIDESHOW_TIME > 0 && playlist_is_source(video_path)) {
            char err[PATH_MAX + 64];
            if (!playlist_load(video_path, is_static_image_path, &slideshow_entries, &slideshow_count,
                               err, sizeof(err))) {
                cflp_error("Slideshow: %s", err);
                exit_slapper(EXIT_FAILURE);
            }
            char *first = strdup(slideshow_entries[0]);
            if (!first) {
                cflp_error("Failed to allocate memory for slideshow path");
                exit_slapper(EXIT_FAILURE);
            }
            free(video_path);
            video_path = first;
            if (VERBOSE)
                cflp_info("Slideshow: %zu images, every %u seconds", slideshow_count, SLIDESHOW_TIME);
        }
        if (SLIDESHOW_TIME > 0 && slideshow_count < 2)
            cflp_warning("slideshow needs a directory or playlist with more than one image; showing a single image");

        // Init render before outputs
        init_egl(&state);
        if (VERBOSE)
            cflp_success("EGL initialized");

        // Detect if input is a static image or video. GIFs count as video
        // when a GIF video decoder is available so they play animated.
        is_image_mode = is_static_image_path(video_path);
        video_is_gif = !is_image_mode && is_gif_file(video_path);

        if (is_image_mode) {
            // Default to fill mode for images only when no scaling mode was requested.
            if (!scaling_mode_explicit) {
                fill_mode = true;
                if (VERBOSE)
                    cflp_info("Image detected, defaulting to fill mode");
            }
            init_image_pipeline();
        } else {
            init_gst(&state);
        }

        // Start IPC server if socket path provided
        if (ipc_socket_path) {
            if (!ipc_init(ipc_socket_path)) {
                cflp_warning("Failed to initialize IPC socket, continuing without IPC");
            }
        }

        if (VERBOSE)
            cflp_success("GStreamer initialized");
    }

    // Setup wayland surfaces
    struct wl_registry *registry = wl_display_get_registry(state.display);
    wl_registry_add_listener(registry, &registry_listener, &state);
    wl_display_roundtrip(state.display);
    if (state.compositor == NULL || state.layer_shell == NULL) {
        cflp_error("Missing a required Wayland interface");
        return EXIT_FAILURE;
    }

    // Check outputs
    wl_display_roundtrip(state.display);
    if (SHOW_OUTPUTS)
        exit(EXIT_SUCCESS);
    if (wl_list_empty(&state.outputs)) {
        cflp_error(":/ sorry about this but we can't seem to find any output.");
        return EXIT_FAILURE;
    }

    // Start monitoring threads after surfaces are ready
    init_threads();

    if (slideshow_count > 1)
        slideshow_schedule();

    // Main Loop
    while (true) {
        struct pollfd fds[3];
        fds[0].fd = wl_display_get_fd(state.display);
        fds[0].events = POLLIN;
        fds[1].fd = wakeup_pipe[0];
        fds[1].events = POLLIN;
        fds[2].fd = ipc_socket_path ? ipc_get_wakeup_fd() : -1;
        fds[2].events = POLLIN;

        // First make sure to call wl_display_prepare_read() before poll() to avoid deadlock
        int wl_display_prepare_read_state = wl_display_prepare_read(state.display);

        // Next flush just before poll()
        if (wl_display_flush(state.display) == -1 && errno != EAGAIN)
            break;

        // Wait for a GStreamer callback, IPC command, or wl_display event
        int nfds = ipc_socket_path ? 3 : 2;
        int poll_timeout = transition_state.active ? 16 : 50;  // Faster polling during transitions
        int poll_result = poll(fds, nfds, poll_timeout);
        if (poll_result == -1 && errno != EINTR)
            break;

        // Handle signals recorded by handle_signal() from normal context.
        // A delivered signal interrupts poll() with EINTR, so this runs
        // immediately after delivery.
        process_pending_signal();

        // Handle stop/exit requests recorded by the monitor threads and the
        // GStreamer bus error path (see request_stop_from_thread()).
        process_pending_stop();


        // If wl_display_prepare_read() was successful as 0
        if (wl_display_prepare_read_state == 0) {
            // Read if we have wl_display events after poll()
            if (fds[0].revents & POLLIN) {
                wl_display_read_events(state.display);
            } else { // Otherwise we must cancel the read
                wl_display_cancel_read(state.display);
            }
        }
        // Process wl_display events without blocking
        // This dispatches frame callbacks and other Wayland events
        // During transitions, frame callbacks will fire here and trigger render() via frame_handle_done()
        if (wl_display_dispatch_pending(state.display) == -1)
            break;

        if (halt_info.stop_render_loop) {
            halt_info.stop_render_loop = 0;
            sleep(2); // Wait at least 2 secs to be killed
        }

        // Handle frame rendering
        if (fds[1].revents & POLLIN) {
            // Empty the pipe
            char tmp[64];
            if (read(wakeup_pipe[0], tmp, sizeof(tmp)) == -1)
                break;

            // Draw frame for all outputs
            struct display_output *output;
            wl_list_for_each(output, &state.outputs, link) {
                // Redraw immediately if not waiting for frame callback
                if (output->frame_callback == NULL) {
                    // Avoid crash when output is destroyed
                    if (output->egl_window && output->egl_surface) {
                        if (VERBOSE == 2)
                            cflp_info("GStreamer is ready to render for %s", output->name);
                        render(output);
                    }
                } else {
                    output->redraw_needed = true;
                }
            }
        }

        // Handle IPC commands
        if (ipc_socket_path && fds[2].revents & POLLIN) {
            if (VERBOSE == 2)
                cflp_info("Main loop: Processing IPC commands");
            execute_ipc_commands();
            if (VERBOSE == 2)
                cflp_info("Main loop: IPC commands processed");
        }

        slideshow_tick();
        
        // During transitions, force continuous rendering
        // We can't rely on frame callbacks for smooth transitions
        if (transition_state.active) {
            struct display_output *output;
            wl_list_for_each(output, &state.outputs, link) {
                if (output->egl_window && output->egl_surface) {
                    // Destroy pending frame callback - we're taking over rendering
                    if (output->frame_callback) {
                        wl_callback_destroy(output->frame_callback);
                        output->frame_callback = NULL;
                    }
                    if (VERBOSE == 2)
                        cflp_info("Transition render triggered");
                    render(output);
                }
            }
        }
    }

    exit_cleanup();
    return EXIT_SUCCESS;
}
