/* Dragging files out to other apps (plat_drag): GLFW only receives drops, so ferret is the drag source itself.
 * Wayland: a wl_data_source on the window's own connection. X11: XDND over a second connection, run modally. Both
 * offer text/uri-list and plain paths, as a copy. */
#define _GNU_SOURCE
#include "core/util.h"
#include <X11/Xatom.h>
#include <X11/Xcursor/Xcursor.h>
#include <X11/Xlib.h>
#include <X11/cursorfont.h>
#include <X11/keysym.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

void *glfwGetCurrentContext(void);
int glfwGetPlatform(void);
struct wl_display *glfwGetWaylandDisplay(void);
struct wl_surface *glfwGetWaylandWindow(void *window);
Display *glfwGetX11Display(void);
Window glfwGetX11Window(void *window);
typedef void (*glfw_mouse_fn)(void *window, int button, int action, int mods);
glfw_mouse_fn glfwSetMouseButtonCallback(void *window, glfw_mouse_fn fn);
#define GLFW_PLATFORM_WAYLAND 0x00060003
#define GLFW_MOUSE_BUTTON_LEFT 0

/* platform.h's, which brings raylib, whose Font clashes with Xlib's */
int plat_drag(const fr_strs *paths, const unsigned char *rgba, int w, int h, int scale);
int replay_running(void);
void drag_init(void);
void drag_shutdown(void);

static char *uri_list, *plain;

static char *put_escaped(char *o, const char *path)
{
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *c = (const unsigned char *)path; *c; c++) {
        if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || strchr("/-._~", *c)) {
            *o++ = (char)*c;
        } else {
            *o++ = '%';
            *o++ = hex[*c >> 4];
            *o++ = hex[*c & 15];
        }
    }
    return o;
}

static void set_payload(const fr_strs *paths)
{
    size_t room = 1;
    for (int i = 0; i < paths->n; i++) room += strlen(paths->v[i]) * 3 + sizeof "file://\r\n";
    free(uri_list), free(plain);
    char *u = uri_list = malloc(room), *p = plain = malloc(room);
    for (int i = 0; i < paths->n; i++) {
        u = stpcpy(u, "file://");
        u = put_escaped(u, paths->v[i]);
        u = stpcpy(u, "\r\n");
        if (i) *p++ = '\n';
        p = stpcpy(p, paths->v[i]);
    }
    *u = *p = 0;
}

/* the release went to the drag, so GLFW and raylib still hold the button down */
static void release_button(void)
{
    void *w = glfwGetCurrentContext();
    glfw_mouse_fn fn = glfwSetMouseButtonCallback(w, NULL);
    glfwSetMouseButtonCallback(w, fn);
    if (fn) fn(w, GLFW_MOUSE_BUTTON_LEFT, 0, 0);
}

/* ---- Wayland ---- */

static struct {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_data_device_manager *manager;
    struct wl_data_device *device;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_surface *icon;
    struct wl_buffer *icon_buffer;
    uint32_t press_serial;
    /* the source is served on its own queue and thread: dropped on ferret itself, GLFW reads the data on the
       window's thread and would wait forever for the send event it is blocking */
    struct wl_event_queue *queue;
    struct wl_data_source *source;
    pthread_t thread;
    int thread_started;
    atomic_int live, stop;
} wl;

static void pointer_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y)
{
    (void)d, (void)p, (void)s, (void)sf, (void)x, (void)y;
}
static void pointer_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf) { (void)d, (void)p, (void)s, (void)sf; }
static void pointer_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) { (void)d, (void)p, (void)t, (void)x, (void)y; }
static void pointer_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t t, uint32_t button, uint32_t state)
{
    (void)d, (void)p, (void)t, (void)button;
    if (state != WL_POINTER_BUTTON_STATE_PRESSED) return;
    wl.press_serial = serial;
    /* a drag holds the pointer, so a press here means the last one ended without telling its source */
    if (wl.live) wl.stop = 1;
}
static void pointer_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis, wl_fixed_t v) { (void)d, (void)p, (void)t, (void)axis, (void)v; }
static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter, .leave = pointer_leave, .motion = pointer_motion, .button = pointer_button, .axis = pointer_axis};

static void seat_capabilities(void *d, struct wl_seat *seat, uint32_t caps)
{
    (void)d;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !wl.pointer) {
        wl.pointer = wl_seat_get_pointer(seat);
        wl_proxy_set_queue((struct wl_proxy *)wl.pointer, NULL);
        wl_pointer_add_listener(wl.pointer, &pointer_listener, NULL);
    }
}
static const struct wl_seat_listener seat_listener = {.capabilities = seat_capabilities};

/* offers are GLFW's business (drops, the clipboard); this device only starts drags */
static void device_offer(void *d, struct wl_data_device *dev, struct wl_data_offer *offer) { (void)d, (void)dev, wl_data_offer_destroy(offer); }
static void device_enter(void *d, struct wl_data_device *dev, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *o)
{
    (void)d, (void)dev, (void)s, (void)sf, (void)x, (void)y, (void)o;
}
static void device_leave(void *d, struct wl_data_device *dev) { (void)d, (void)dev; }
static void device_motion(void *d, struct wl_data_device *dev, uint32_t t, wl_fixed_t x, wl_fixed_t y) { (void)d, (void)dev, (void)t, (void)x, (void)y; }
static void device_drop(void *d, struct wl_data_device *dev) { (void)d, (void)dev; }
static void device_selection(void *d, struct wl_data_device *dev, struct wl_data_offer *o) { (void)d, (void)dev, (void)o; }
static const struct wl_data_device_listener device_listener = {.data_offer = device_offer, .enter = device_enter, .leave = device_leave,
                                                               .motion = device_motion, .drop = device_drop, .selection = device_selection};

static void global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version)
{
    (void)d;
    if (!strcmp(iface, wl_seat_interface.name) && !wl.seat) {
        wl.seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
        wl_proxy_set_queue((struct wl_proxy *)wl.seat, NULL);
        wl_seat_add_listener(wl.seat, &seat_listener, NULL);
    } else if (!strcmp(iface, wl_data_device_manager_interface.name) && version >= 3 && !wl.manager) {
        wl.manager = wl_registry_bind(r, name, &wl_data_device_manager_interface, 3);
        wl_proxy_set_queue((struct wl_proxy *)wl.manager, NULL);
    } else if (!strcmp(iface, wl_compositor_interface.name) && version >= 3 && !wl.compositor) {
        /* 3 for the buffer scale; 4 at most, so an attach may still carry the icon's offset */
        wl.compositor = wl_registry_bind(r, name, &wl_compositor_interface, version < 4 ? version : 4);
        wl_proxy_set_queue((struct wl_proxy *)wl.compositor, NULL);
    } else if (!strcmp(iface, wl_shm_interface.name) && !wl.shm) {
        wl.shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
        wl_proxy_set_queue((struct wl_proxy *)wl.shm, NULL);
    }
}
static void global_remove(void *d, struct wl_registry *r, uint32_t name) { (void)d, (void)r, (void)name; }
static const struct wl_registry_listener registry_listener = {.global = global, .global_remove = global_remove};

static void source_target(void *d, struct wl_data_source *s, const char *mime) { (void)d, (void)s, (void)mime; }
static void source_send(void *d, struct wl_data_source *s, const char *mime, int32_t fd)
{
    (void)d, (void)s;
    const char *text = !strcmp(mime, "text/uri-list") ? uri_list : plain;
    size_t left = strlen(text);
    while (left) {
        ssize_t n = write(fd, text, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        text += n, left -= (size_t)n;
    }
    close(fd);
}
static void source_end(void *d, struct wl_data_source *s)
{
    (void)d;
    wl_data_source_destroy(s);
    wl.source = NULL;
    wl.live = 0;
}
static void source_performed(void *d, struct wl_data_source *s) { (void)d, (void)s; }
static void source_action(void *d, struct wl_data_source *s, uint32_t a) { (void)d, (void)s, (void)a; }
static const struct wl_data_source_listener source_listener = {.target = source_target, .send = source_send, .cancelled = source_end,
                                                               .dnd_drop_performed = source_performed, .dnd_finished = source_end,
                                                               .action = source_action};

static void *serve(void *arg)
{
    (void)arg;
    int fd = wl_display_get_fd(wl.display);
    while (wl.live && !wl.stop) {
        while (wl_display_prepare_read_queue(wl.display, wl.queue) != 0) wl_display_dispatch_queue_pending(wl.display, wl.queue);
        wl_display_flush(wl.display);
        struct pollfd p = {fd, POLLIN, 0};
        int ready = poll(&p, 1, 200) > 0;
        if (ready ? wl_display_read_events(wl.display) < 0 : (wl_display_cancel_read(wl.display), 0)) break;
        if (wl_display_dispatch_queue_pending(wl.display, wl.queue) < 0) break;
    }
    if (wl.source) wl_data_source_destroy(wl.source);
    wl.source = NULL;
    wl_display_flush(wl.display);
    wl.live = 0;
    return NULL;
}

static void join_thread(void)
{
    if (!wl.thread_started) return;
    pthread_join(wl.thread, NULL);
    wl.thread_started = 0;
}

static void drop_icon(void)
{
    if (wl.icon) wl_surface_destroy(wl.icon);
    if (wl.icon_buffer) wl_buffer_destroy(wl.icon_buffer);
    wl.icon = NULL;
    wl.icon_buffer = NULL;
}

/* ARGB8888 is premultiplied */
static struct wl_buffer *icon_buffer(const unsigned char *rgba, int w, int h)
{
    size_t size = (size_t)w * (size_t)h * 4;
    int fd = memfd_create("ferret-drag", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    unsigned char *px = ftruncate(fd, (off_t)size) ? MAP_FAILED : mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) {
        close(fd);
        return NULL;
    }
    for (size_t i = 0; i < size; i += 4) {
        unsigned a = rgba[i + 3];
        px[i] = (unsigned char)(rgba[i + 2] * a / 255);
        px[i + 1] = (unsigned char)(rgba[i + 1] * a / 255);
        px[i + 2] = (unsigned char)(rgba[i] * a / 255);
        px[i + 3] = (unsigned char)a;
    }
    munmap(px, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(wl.shm, fd, (int32_t)size);
    struct wl_buffer *b = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return b;
}

static int wl_drag(const unsigned char *rgba, int w, int h, int scale)
{
    if (!wl.manager || !wl.device || !wl.press_serial) return -1;
    drop_icon();
    if (rgba && w > 0 && h > 0 && wl.compositor && wl.shm && (wl.icon_buffer = icon_buffer(rgba, w, h)))
        wl.icon = wl_compositor_create_surface(wl.compositor);
    if (!wl.queue) wl.queue = wl_display_create_queue(wl.display);
    struct wl_data_device_manager *on_queue = wl_proxy_create_wrapper(wl.manager);
    wl_proxy_set_queue((struct wl_proxy *)on_queue, wl.queue);
    wl.source = wl_data_device_manager_create_data_source(on_queue);
    wl_proxy_wrapper_destroy(on_queue);
    wl_data_source_add_listener(wl.source, &source_listener, NULL);
    wl_data_source_offer(wl.source, "text/uri-list");
    wl_data_source_offer(wl.source, "text/plain;charset=utf-8");
    wl_data_source_set_actions(wl.source, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    wl.live = 1;
    wl.stop = 0;
    wl_data_device_start_drag(wl.device, wl.source, glfwGetWaylandWindow(glfwGetCurrentContext()), wl.icon, wl.press_serial);
    if (wl.icon) {
        /* below and right of the pointer, in surface units */
        wl_surface_set_buffer_scale(wl.icon, scale);
        wl_surface_attach(wl.icon, wl.icon_buffer, 12, 16);
        wl_surface_damage(wl.icon, 0, 0, INT32_MAX, INT32_MAX);
        wl_surface_commit(wl.icon);
    }
    wl_display_flush(wl.display);
    if (pthread_create(&wl.thread, NULL, serve, NULL)) {
        wl_data_source_destroy(wl.source);
        wl.source = NULL, wl.live = 0;
        return -1;
    }
    wl.thread_started = 1;
    return 0;
}

/* ---- X11: XDND version 5, the pointer and Escape grabbed until the release ---- */

static struct {
    Atom aware, selection, enter, position, status, leave, drop, finished, copy, uri_list, plain, utf8, targets;
} xa;

static Window aware_under_pointer(Display *d, Window root, Window self, int *version)
{
    Window w = root;
    for (int depth = 0; depth < 32; depth++) {
        Window r, child;
        int rx, ry, wx, wy;
        unsigned mask;
        if (!XQueryPointer(d, w, &r, &child, &rx, &ry, &wx, &wy, &mask)) return None;
        if (w != root) {
            Atom type;
            int format;
            unsigned long n, after;
            unsigned char *v = NULL;
            if (XGetWindowProperty(d, w, xa.aware, 0, 1, False, XA_ATOM, &type, &format, &n, &after, &v) == Success && v && n) {
                *version = (int)*(Atom *)v;
                XFree(v);
                return w == self ? None : w;
            }
            if (v) XFree(v);
        }
        if (!child) return None;
        w = child;
    }
    return None;
}

static void send_message(Display *d, Window to, Atom type, long l0, long l1, long l2, long l3, long l4)
{
    XEvent e = {0};
    e.xclient.type = ClientMessage;
    e.xclient.window = to;
    e.xclient.message_type = type;
    e.xclient.format = 32;
    e.xclient.data.l[0] = l0, e.xclient.data.l[1] = l1, e.xclient.data.l[2] = l2, e.xclient.data.l[3] = l3, e.xclient.data.l[4] = l4;
    XSendEvent(d, to, False, NoEventMask, &e);
}

static void answer_request(Display *d, XSelectionRequestEvent *r)
{
    XEvent e = {0};
    e.xselection.type = SelectionNotify;
    e.xselection.requestor = r->requestor;
    e.xselection.selection = r->selection;
    e.xselection.target = r->target;
    e.xselection.time = r->time;
    Atom prop = r->property ? r->property : r->target;
    if (r->target == xa.targets) {
        Atom offered[] = {xa.targets, xa.uri_list, xa.plain, xa.utf8};
        XChangeProperty(d, r->requestor, prop, XA_ATOM, 32, PropModeReplace, (unsigned char *)offered, 4);
        e.xselection.property = prop;
    } else if (r->target == xa.uri_list || r->target == xa.plain || r->target == xa.utf8) {
        const char *text = r->target == xa.uri_list ? uri_list : plain;
        XChangeProperty(d, r->requestor, prop, r->target, 8, PropModeReplace, (const unsigned char *)text, (int)strlen(text));
        e.xselection.property = prop;
    }
    XSendEvent(d, r->requestor, False, NoEventMask, &e);
}

/* 0 when nothing came within ms */
static int next_event(Display *d, XEvent *e, int ms)
{
    if (!XPending(d)) {
        XFlush(d);
        struct pollfd p = {ConnectionNumber(d), POLLIN, 0};
        if (poll(&p, 1, ms) <= 0 || !XPending(d)) return 0;
    }
    XNextEvent(d, e);
    return 1;
}

static int x11_drag(void)
{
    Display *own = glfwGetX11Display();
    Window self = glfwGetX11Window(glfwGetCurrentContext());
    Display *d = XOpenDisplay(NULL);
    if (!own || !d) {
        if (d) XCloseDisplay(d);
        return -1;
    }
    xa.aware = XInternAtom(d, "XdndAware", False), xa.selection = XInternAtom(d, "XdndSelection", False);
    xa.enter = XInternAtom(d, "XdndEnter", False), xa.position = XInternAtom(d, "XdndPosition", False);
    xa.status = XInternAtom(d, "XdndStatus", False), xa.leave = XInternAtom(d, "XdndLeave", False);
    xa.drop = XInternAtom(d, "XdndDrop", False), xa.finished = XInternAtom(d, "XdndFinished", False);
    xa.copy = XInternAtom(d, "XdndActionCopy", False), xa.uri_list = XInternAtom(d, "text/uri-list", False);
    xa.plain = XInternAtom(d, "text/plain;charset=utf-8", False), xa.utf8 = XInternAtom(d, "UTF8_STRING", False);
    xa.targets = XInternAtom(d, "TARGETS", False);
    Window root = DefaultRootWindow(d);
    Window src = XCreateSimpleWindow(d, root, -10, -10, 1, 1, 0, 0, 0);
    XSetSelectionOwner(d, xa.selection, src, CurrentTime);
    /* the press's implicit grab is GLFW's: let it go so this connection can take the pointer */
    XUngrabPointer(own, CurrentTime);
    XFlush(own);
    /* XDND has no drag image: the cursor theme's copy cursor shows the drag */
    Cursor cursor = XcursorLibraryLoadCursor(d, "dnd-copy");
    if (!cursor) cursor = XcursorLibraryLoadCursor(d, "copy");
    if (!cursor) cursor = XCreateFontCursor(d, XC_plus);
    int grabbed = XGrabPointer(d, root, False, ButtonReleaseMask | PointerMotionMask, GrabModeAsync, GrabModeAsync, None, cursor, CurrentTime) ==
                  GrabSuccess;
    if (grabbed) XGrabKeyboard(d, root, False, GrabModeAsync, GrabModeAsync, CurrentTime);
    Window target = None;
    int version = 0, accepted = 0, waiting = 0, moved = 0, done = !grabbed, dropped = 0;
    int x = 0, y = 0;
    Time t = CurrentTime;
    double deadline = 0;
    while (!done) {
        XEvent e;
        if (!next_event(d, &e, 100)) {
            if (dropped && fr_now() > deadline) done = 1;
            continue;
        }
        if (e.type == MotionNotify && !dropped) {
            x = e.xmotion.x_root, y = e.xmotion.y_root, t = e.xmotion.time;
            int v = 0;
            Window under = aware_under_pointer(d, root, self, &v);
            if (under != target) {
                if (target) send_message(d, target, xa.leave, (long)src, 0, 0, 0, 0);
                target = under, version = v > 5 ? 5 : v, accepted = waiting = 0;
                if (target) send_message(d, target, xa.enter, (long)src, (long)version << 24, (long)xa.uri_list, (long)xa.plain, (long)xa.utf8);
            }
            moved = 1;
        } else if (e.type == ButtonRelease && !dropped) {
            t = e.xbutton.time;
            if (target && accepted) {
                send_message(d, target, xa.drop, (long)src, 0, (long)t, 0, 0);
                dropped = 1, deadline = fr_now() + 5;
                XUngrabKeyboard(d, CurrentTime);
                XUngrabPointer(d, CurrentTime);
            } else {
                if (target) send_message(d, target, xa.leave, (long)src, 0, 0, 0, 0);
                done = 1;
            }
        } else if (e.type == KeyPress && !dropped && XLookupKeysym(&e.xkey, 0) == XK_Escape) {
            if (target) send_message(d, target, xa.leave, (long)src, 0, 0, 0, 0);
            done = 1;
        } else if (e.type == ClientMessage && e.xclient.message_type == xa.status && (Window)e.xclient.data.l[0] == target) {
            accepted = (int)(e.xclient.data.l[1] & 1), waiting = 0;
        } else if (e.type == ClientMessage && e.xclient.message_type == xa.finished) {
            done = 1;
        } else if (e.type == SelectionRequest) {
            answer_request(d, &e.xselectionrequest);
        }
        /* one position at a time: the next waits for the target's status */
        if (!done && !dropped && target && moved && !waiting) {
            send_message(d, target, xa.position, (long)src, 0, ((long)x << 16) | (y & 0xffff), (long)t, (long)xa.copy);
            waiting = 1, moved = 0;
        }
    }
    XUngrabKeyboard(d, CurrentTime);
    XUngrabPointer(d, CurrentTime);
    XFreeCursor(d, cursor);
    XDestroyWindow(d, src);
    XCloseDisplay(d);
    return grabbed ? 0 : -1;
}

/* ---- the seam ---- */

static int on_wayland(void) { return glfwGetPlatform() == GLFW_PLATFORM_WAYLAND; }

void drag_init(void)
{
    if (!on_wayland() || !(wl.display = glfwGetWaylandDisplay())) return;
    /* bound on a queue of its own, so the roundtrip dispatches none of GLFW's events; what it binds moves to the
       default queue, which GLFW dispatches */
    struct wl_event_queue *q = wl_display_create_queue(wl.display);
    struct wl_display *on_q = wl_proxy_create_wrapper(wl.display);
    wl_proxy_set_queue((struct wl_proxy *)on_q, q);
    wl.registry = wl_display_get_registry(on_q);
    wl_proxy_wrapper_destroy(on_q);
    wl_registry_add_listener(wl.registry, &registry_listener, NULL);
    wl_display_roundtrip_queue(wl.display, q);
    wl_registry_destroy(wl.registry);
    wl.registry = NULL;
    wl_event_queue_destroy(q);
    if (wl.seat && wl.manager) {
        wl.device = wl_data_device_manager_get_data_device(wl.manager, wl.seat);
        wl_data_device_add_listener(wl.device, &device_listener, NULL);
    }
}

void drag_shutdown(void)
{
    if (!wl.display) return;
    wl.stop = 1;
    join_thread();
    drop_icon();
    if (wl.compositor) wl_compositor_destroy(wl.compositor);
    if (wl.shm) wl_shm_destroy(wl.shm);
    if (wl.device) wl_data_device_release(wl.device);
    if (wl.pointer) wl_pointer_destroy(wl.pointer);
    if (wl.manager) wl_data_device_manager_destroy(wl.manager);
    if (wl.seat) wl_seat_destroy(wl.seat);
    if (wl.queue) wl_event_queue_destroy(wl.queue);
    free(uri_list), free(plain);
    memset(&wl, 0, sizeof wl);
    uri_list = plain = NULL;
}

int plat_drag(const fr_strs *paths, const unsigned char *rgba, int w, int h, int scale)
{
    if (replay_running() || !paths->n) return -1;
    if (on_wayland()) {
        if (wl.live) return -1;
        join_thread();
    }
    set_payload(paths);
    int r = on_wayland() ? wl_drag(rgba, w, h, scale < 1 ? 1 : scale) : x11_drag();
    if (!r) release_button();
    return r;
}
