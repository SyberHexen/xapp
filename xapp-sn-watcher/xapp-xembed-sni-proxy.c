/* Shows old-style X11 (XEmbed) tray icons as StatusNotifierItems on Wayland.
 *
 * Under Wayland nothing on the Xwayland screen manages the X11 system tray
 * (Cinnamon's tray manager only runs on X11), so applications that only know
 * the XEmbed protocol (Wine, older GTK 2 and Java applications) find no tray
 * and either show nothing or a fallback window of their own.
 *
 * This takes the X11 tray selection on Xwayland, docks each icon in an
 * invisible container window of its own, and publishes it as a
 * StatusNotifierItem with the icon's image, which xapp-sn-watcher hands to
 * the panel like any other.  Clicks on the panel icon are passed back to the
 * docked icon: its container is moved next to the panel's icon and the
 * click is made there with XTEST, so the application sees a real pointer
 * click in the right place and opens its menus there.
 */

#include <stdlib.h>
#include <string.h>

#include <gio/gio.h>
#include <glib-unix.h>

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xrandr.h>

#define WATCHER_NAME "org.kde.StatusNotifierWatcher"
#define WATCHER_PATH "/StatusNotifierWatcher"
#define WATCHER_INTERFACE "org.kde.StatusNotifierWatcher"
#define ITEM_INTERFACE "org.kde.StatusNotifierItem"
#define ITEM_PATH_PREFIX "/org/x/XEmbedSniProxy/Item"

/* Logical size of a docked icon, multiplied by the Xwayland scale. */
#define ICON_SIZE 24

/* Where containers wait while they aren't being clicked: outside every
 * monitor, so the compositor never shows them. */
#define PARK_OFFSET -10000

/* How long a container stays by the panel's icon after a click. Menus an
 * application opens for the click keep their own grab and windows. */
#define PARK_DELAY_MS 500

#define SYSTEM_TRAY_REQUEST_DOCK 0
#define XEMBED_EMBEDDED_NOTIFY 0
#define XEMBED_MAPPED (1 << 0)

/* The proxy runs where xapp-sn-watcher does, which shows its items. */
#define STATUS_ICON_SCHEMA "org.x.apps.statusicon"
#define ENABLED_DESKTOPS_KEY "status-notifier-enabled-desktops"

static const gchar item_xml[] =
    "<node>"
    "  <interface name='org.kde.StatusNotifierItem'>"
    "    <property name='Category' type='s' access='read'/>"
    "    <property name='Id' type='s' access='read'/>"
    "    <property name='Title' type='s' access='read'/>"
    "    <property name='Status' type='s' access='read'/>"
    "    <property name='WindowId' type='u' access='read'/>"
    "    <property name='IconName' type='s' access='read'/>"
    "    <property name='IconPixmap' type='a(iiay)' access='read'/>"
    "    <property name='OverlayIconName' type='s' access='read'/>"
    "    <property name='OverlayIconPixmap' type='a(iiay)' access='read'/>"
    "    <property name='AttentionIconName' type='s' access='read'/>"
    "    <property name='AttentionIconPixmap' type='a(iiay)' access='read'/>"
    "    <property name='AttentionMovieName' type='s' access='read'/>"
    "    <property name='ToolTip' type='(sa(iiay)ss)' access='read'/>"
    "    <property name='ItemIsMenu' type='b' access='read'/>"
    "    <method name='ContextMenu'><arg name='x' type='i' direction='in'/><arg name='y' type='i' direction='in'/></method>"
    "    <method name='Activate'><arg name='x' type='i' direction='in'/><arg name='y' type='i' direction='in'/></method>"
    "    <method name='SecondaryActivate'><arg name='x' type='i' direction='in'/><arg name='y' type='i' direction='in'/></method>"
    "    <method name='Scroll'><arg name='delta' type='i' direction='in'/><arg name='orientation' type='s' direction='in'/></method>"
    "    <signal name='NewTitle'/>"
    "    <signal name='NewIcon'/>"
    "    <signal name='NewStatus'><arg name='status' type='s'/></signal>"
    "    <signal name='NewToolTip'/>"
    "  </interface>"
    "</node>";

typedef struct
{
    Window icon;
    Window container;
    Damage damage;
    gint size;

    guint id;
    gchar *path;
    /* A connection of its own: the watcher drops an item when its bus name
     * goes away, so closing it takes the icon off the panel. */
    GDBusConnection *bus;
    guint registration_id;

    gchar *sni_id;
    gchar *title;
    GBytes *pixels; /* ARGB32, network byte order, pixels_size x pixels_size */
    gint pixels_size;

    guint capture_id;
    guint park_id;

    /* The icon window is still a child of the container */
    gboolean embedded;
    /* The icon window is mapped; the item is Passive while it isn't */
    gboolean mapped;

    /* Where the panel last showed the icon, in X coordinates */
    gint last_x;
    gint last_y;
    gboolean has_position;
} TrayIcon;

typedef struct
{
    Display *display;
    gint screen;
    Window root;
    Window manager;
    Visual *argb_visual;
    Colormap argb_colormap;
    gint damage_event_base;

    Atom tray_selection;
    Atom tray_opcode;
    Atom tray_visual;
    Atom tray_orientation;
    Atom manager_atom;
    Atom xembed;
    Atom xembed_info;
    Atom net_wm_name;
    Atom net_wm_pid;
    Atom utf8_string;
    Atom opacity;

    GDBusConnection *bus;
    GDBusNodeInfo *node_info;
    gboolean watcher_present;

    GHashTable *icons; /* Window icon -> TrayIcon */
    guint next_id;

    GMainLoop *loop;
} Proxy;

static Proxy proxy;
static gboolean x_error;

static int
handle_x_error (Display     *display,
                XErrorEvent *event)
{
    x_error = TRUE;
    return 0;
}

static void
trap_errors (void)
{
    XSync (proxy.display, False);
    x_error = FALSE;
}

static gboolean
untrap_errors (void)
{
    XSync (proxy.display, False);
    return x_error;
}

/* The scale Muffin draws Xwayland at: X11 coordinates are logical
 * coordinates times this. */
static gint
get_xwayland_scale (void)
{
    g_autoptr(GVariant) state = NULL;
    g_autoptr(GVariant) props = NULL;
    gint32 scale = 1;

    state = g_dbus_connection_call_sync (proxy.bus,
                                         "org.cinnamon.Muffin.DisplayConfig",
                                         "/org/cinnamon/Muffin/DisplayConfig",
                                         "org.cinnamon.Muffin.DisplayConfig",
                                         "GetCurrentState",
                                         NULL, NULL,
                                         G_DBUS_CALL_FLAGS_NONE,
                                         1000, NULL, NULL);
    if (state == NULL)
        return 1;

    props = g_variant_get_child_value (state, 3);
    if (!g_variant_lookup (props, "legacy-ui-scaling-factor", "i", &scale) || scale < 1)
        scale = 1;

    return scale;
}

static gchar *
get_utf8_property (Window window,
                   Atom   property)
{
    Atom type;
    gint format;
    gulong n_items, bytes_after;
    guchar *data = NULL;
    gchar *result = NULL;

    trap_errors ();
    if (XGetWindowProperty (proxy.display, window, property, 0, 1024, False,
                            proxy.utf8_string, &type, &format, &n_items,
                            &bytes_after, &data) == Success &&
        data != NULL && type == proxy.utf8_string && format == 8 && n_items > 0)
    {
        result = g_strndup ((gchar *) data, n_items);
    }
    if (data)
        XFree (data);
    untrap_errors ();

    if (result && !g_utf8_validate (result, -1, NULL))
        g_clear_pointer (&result, g_free);

    return result;
}

static gulong
get_window_pid (Window window)
{
    Atom type;
    gint format;
    gulong n_items, bytes_after, pid = 0;
    guchar *data = NULL;

    trap_errors ();
    if (XGetWindowProperty (proxy.display, window, proxy.net_wm_pid, 0, 1, False,
                            XA_CARDINAL, &type, &format, &n_items,
                            &bytes_after, &data) == Success &&
        data != NULL && type == XA_CARDINAL && format == 32 && n_items == 1)
    {
        pid = *(gulong *) data;
    }
    if (data)
        XFree (data);
    untrap_errors ();

    return pid;
}

/* Wine draws every Windows tray icon from its explorer.exe helper, so the
 * icon window only names that. The helper's Wine prefix is the closest
 * thing to the application: Bottles names it after the bottle. */
static gchar *
get_wine_prefix_name (gulong pid)
{
    g_autofree gchar *environ_path = g_strdup_printf ("/proc/%lu/environ", pid);
    g_autofree gchar *environ = NULL;
    gsize length, offset;

    if (pid == 0 || !g_file_get_contents (environ_path, &environ, &length, NULL))
        return NULL;

    for (offset = 0; offset < length; offset += strlen (environ + offset) + 1)
    {
        const gchar *entry = environ + offset;

        if (g_str_has_prefix (entry, "WINEPREFIX="))
        {
            g_autofree gchar *prefix = g_strdup (entry + strlen ("WINEPREFIX="));
            g_autofree gchar *name = NULL;

            while (g_str_has_suffix (prefix, "/") && strlen (prefix) > 1)
                prefix[strlen (prefix) - 1] = '\0';

            name = g_path_get_basename (prefix);

            if (g_strcmp0 (name, ".wine") == 0 || g_strcmp0 (name, "pfx") == 0)
                return NULL;

            return g_steal_pointer (&name);
        }
    }

    return NULL;
}

static gchar *
get_process_name (Window window)
{
    gulong pid = get_window_pid (window);
    g_autofree gchar *comm_path = NULL;
    gchar *comm = NULL;

    if (pid == 0)
        return NULL;

    comm_path = g_strdup_printf ("/proc/%lu/comm", pid);
    if (!g_file_get_contents (comm_path, &comm, NULL, NULL))
        return NULL;

    return g_strstrip (comm);
}

/* Names the item after the application: the icon window's WM_CLASS, its
 * process, or its title. */
static void
read_names (TrayIcon *icon)
{
    XClassHint hint = { NULL, NULL };
    gchar *name;

    name = get_utf8_property (icon->icon, proxy.net_wm_name);
    if (name == NULL)
    {
        gchar *legacy = NULL;

        trap_errors ();
        if (XFetchName (proxy.display, icon->icon, &legacy) && legacy)
        {
            name = g_strdup (legacy);
            XFree (legacy);
        }
        untrap_errors ();
    }

    trap_errors ();
    XGetClassHint (proxy.display, icon->icon, &hint);
    untrap_errors ();

    if (g_strcmp0 (hint.res_class, "explorer.exe") == 0)
    {
        gchar *prefix_name = get_wine_prefix_name (get_window_pid (icon->icon));

        icon->sni_id = g_strdup_printf ("wine-%s", prefix_name ? prefix_name : "tray");
        if (name == NULL || *name == '\0')
        {
            g_free (name);
            name = prefix_name ? prefix_name : g_strdup ("Wine");
        }
        else
            g_free (prefix_name);
    }
    else if (hint.res_class && *hint.res_class)
        icon->sni_id = g_strdup (hint.res_class);
    else if (hint.res_name && *hint.res_name)
        icon->sni_id = g_strdup (hint.res_name);
    else
        icon->sni_id = get_process_name (icon->icon);

    if (icon->sni_id == NULL)
        icon->sni_id = g_strdup_printf ("xembed-%u", icon->id);

    if (name && *name == '\0')
        g_clear_pointer (&name, g_free);

    icon->title = name ? name : g_strdup (icon->sni_id);

    if (hint.res_name)
        XFree (hint.res_name);
    if (hint.res_class)
        XFree (hint.res_class);
}

static void queue_capture (TrayIcon *icon);

static void
emit_item_signal_with_parameters (TrayIcon    *icon,
                                  const gchar *signal,
                                  GVariant    *parameters)
{
    if (icon->registration_id == 0)
    {
        if (parameters)
            g_variant_unref (g_variant_ref_sink (parameters));
        return;
    }

    g_dbus_connection_emit_signal (icon->bus, NULL, icon->path, ITEM_INTERFACE,
                                   signal, parameters, NULL);
}

static void
emit_item_signal (TrayIcon    *icon,
                  const gchar *signal)
{
    emit_item_signal_with_parameters (icon, signal, NULL);
}

static const gchar *
get_status (TrayIcon *icon)
{
    return icon->mapped ? "Active" : "Passive";
}

/* Whether the client wants its icon shown: the XEMBED_MAPPED flag of its
 * _XEMBED_INFO. Icons without the property are shown, as other trays do. */
static gboolean
get_xembed_mapped (Window window)
{
    Atom type;
    gint format;
    gulong n_items, bytes_after;
    guchar *data = NULL;
    gboolean mapped = TRUE;

    trap_errors ();
    if (XGetWindowProperty (proxy.display, window, proxy.xembed_info, 0, 2, False,
                            proxy.xembed_info, &type, &format, &n_items,
                            &bytes_after, &data) == Success &&
        data != NULL && type == proxy.xembed_info && format == 32 && n_items >= 2)
    {
        mapped = (((gulong *) data)[1] & XEMBED_MAPPED) != 0;
    }
    if (data)
        XFree (data);
    untrap_errors ();

    return mapped;
}

static void
set_icon_mapped (TrayIcon *icon,
                 gboolean  mapped)
{
    if (icon->mapped == mapped)
        return;

    icon->mapped = mapped;
    g_debug ("Tray icon '%s' is now %s", icon->sni_id, get_status (icon));

    emit_item_signal_with_parameters (icon, "NewStatus",
                                      g_variant_new ("(s)", get_status (icon)));
    if (mapped)
        queue_capture (icon);
}

/* Maps or unmaps the icon as its _XEMBED_INFO asks. */
static void
apply_xembed_info (TrayIcon *icon)
{
    gboolean wanted = get_xembed_mapped (icon->icon);

    trap_errors ();
    if (wanted)
        XMapWindow (proxy.display, icon->icon);
    else
        XUnmapWindow (proxy.display, icon->icon);
    untrap_errors ();
}

/* Some applications draw their icon smaller than the window they're given,
 * in one corner. The panel scales the image to its icon size, so trim the
 * transparent border and centre what's left in a square. Takes and returns
 * a size x size ARGB32 image; *side_out is the new side. */
static guint8 *
crop_to_content (guint8 *pixels,
                 gint    size,
                 gint   *side_out)
{
    gint x, y, x1 = size, y1 = size, x2 = -1, y2 = -1, side, ox, oy;
    guint8 *out;

    for (y = 0; y < size; y++)
    {
        for (x = 0; x < size; x++)
        {
            if (pixels[(y * size + x) * 4] == 0)
                continue;

            x1 = MIN (x1, x);
            y1 = MIN (y1, y);
            x2 = MAX (x2, x);
            y2 = MAX (y2, y);
        }
    }

    side = MAX (x2 - x1 + 1, y2 - y1 + 1);
    if (x2 < 0 || side >= size)
    {
        *side_out = size;
        return pixels;
    }

    out = g_malloc0 (side * side * 4);
    ox = (side - (x2 - x1 + 1)) / 2;
    oy = (side - (y2 - y1 + 1)) / 2;

    for (y = y1; y <= y2; y++)
        memcpy (out + ((y - y1 + oy) * side + ox) * 4,
                pixels + (y * size + x1) * 4,
                (x2 - x1 + 1) * 4);

    g_free (pixels);
    *side_out = side;

    return out;
}

/* Reads what the icon shows into straight-alpha ARGB32 in network byte
 * order, as StatusNotifierItem expects it. */
static gboolean
capture_icon (gpointer user_data)
{
    TrayIcon *icon = user_data;
    XWindowAttributes attrs;
    XImage *image;
    guint8 *out;
    gint x, y, w, h, side;
    gboolean has_alpha, empty = TRUE;

    icon->capture_id = 0;

    trap_errors ();
    if (!XGetWindowAttributes (proxy.display, icon->icon, &attrs) || untrap_errors ())
        return G_SOURCE_REMOVE;

    w = MIN (attrs.width, icon->size);
    h = MIN (attrs.height, icon->size);
    if (w <= 0 || h <= 0 || attrs.map_state != IsViewable)
        return G_SOURCE_REMOVE;

    trap_errors ();
    image = XGetImage (proxy.display, icon->icon, 0, 0, w, h, AllPlanes, ZPixmap);
    if (untrap_errors () || image == NULL)
    {
        if (image)
            XDestroyImage (image);
        return G_SOURCE_REMOVE;
    }

    has_alpha = attrs.depth == 32;
    out = g_malloc0 (icon->size * icon->size * 4);

    for (y = 0; y < h; y++)
    {
        for (x = 0; x < w; x++)
        {
            gulong pixel = XGetPixel (image, x, y);
            guint a = has_alpha ? (pixel >> 24) & 0xff : 0xff;
            guint r = (pixel >> 16) & 0xff;
            guint g = (pixel >> 8) & 0xff;
            guint b = pixel & 0xff;
            guint8 *p = out + (y * icon->size + x) * 4;

            /* X ARGB visuals are premultiplied. */
            if (a != 0 && a != 0xff)
            {
                r = MIN (0xff, r * 0xff / a);
                g = MIN (0xff, g * 0xff / a);
                b = MIN (0xff, b * 0xff / a);
            }

            p[0] = a;
            p[1] = r;
            p[2] = g;
            p[3] = b;

            if (a != 0)
                empty = FALSE;
        }
    }

    XDestroyImage (image);

    if (empty)
    {
        g_free (out);
        return G_SOURCE_REMOVE;
    }

    out = crop_to_content (out, icon->size, &side);

    if (icon->pixels && icon->pixels_size == side &&
        memcmp (g_bytes_get_data (icon->pixels, NULL), out, side * side * 4) == 0)
    {
        g_free (out);
        return G_SOURCE_REMOVE;
    }

    g_clear_pointer (&icon->pixels, g_bytes_unref);
    icon->pixels = g_bytes_new_take (out, side * side * 4);
    icon->pixels_size = side;

    emit_item_signal (icon, "NewIcon");

    return G_SOURCE_REMOVE;
}

static void
queue_capture (TrayIcon *icon)
{
    if (icon->capture_id == 0)
        icon->capture_id = g_timeout_add (50, capture_icon, icon);
}

static void
move_container (TrayIcon *icon,
                gint      x,
                gint      y)
{
    trap_errors ();
    XMoveWindow (proxy.display, icon->container, x, y);
    XRaiseWindow (proxy.display, icon->container);
    untrap_errors ();
}

static gboolean
park_container (gpointer user_data)
{
    TrayIcon *icon = user_data;

    icon->park_id = 0;
    move_container (icon, PARK_OFFSET, PARK_OFFSET);

    return G_SOURCE_REMOVE;
}

/* Puts the docked icon next to X position x, y, ready for XTEST input.
 *
 * x, y is the corner of the panel's icon that faces away from the screen
 * edge the panel is on (the side its menus open to). The icon goes just
 * past it, off the panel: Xwayland takes XTEST input wherever the real
 * pointer is, and a window under the real pointer would take it from the
 * panel (an auto-hiding panel then hides). Menus the application opens at
 * the pointer still open by the panel's icon. */
static void
put_icon_at (TrayIcon *icon,
             gint      x,
             gint      y)
{
    XRRMonitorInfo *monitors;
    gint n_monitors = 0, i;
    gint ix = x - icon->size / 2;
    gint iy = y - icon->size / 2;

    g_clear_handle_id (&icon->park_id, g_source_remove);

    icon->last_x = x;
    icon->last_y = y;
    icon->has_position = TRUE;

    monitors = XRRGetMonitors (proxy.display, proxy.root, True, &n_monitors);
    for (i = 0; i < n_monitors; i++)
    {
        XRRMonitorInfo *m = &monitors[i];
        gint to_top, to_bottom, to_left, to_right, nearest;

        if (x < m->x || x > m->x + m->width || y < m->y || y > m->y + m->height)
            continue;

        to_top = y - m->y;
        to_bottom = m->y + m->height - y;
        to_left = x - m->x;
        to_right = m->x + m->width - x;
        nearest = MIN (MIN (to_top, to_bottom), MIN (to_left, to_right));

        if (nearest == to_top)
            iy = y + 1;
        else if (nearest == to_bottom)
            iy = y - icon->size - 1;
        else if (nearest == to_left)
            ix = x + 1;
        else
            ix = x - icon->size - 1;
        break;
    }
    if (monitors)
        XRRFreeMonitors (monitors);

    move_container (icon, ix, iy);
    XTestFakeMotionEvent (proxy.display, proxy.screen,
                          ix + icon->size / 2, iy + icon->size / 2, CurrentTime);

    icon->park_id = g_timeout_add (PARK_DELAY_MS, park_container, icon);
}

/* Makes a click on the docked icon at logical position x, y (where the
 * panel shows it) with XTEST. */
static void
click_icon (TrayIcon *icon,
            gint      x,
            gint      y,
            guint     button)
{
    gint scale = get_xwayland_scale ();

    put_icon_at (icon, x * scale, y * scale);

    XTestFakeButtonEvent (proxy.display, button, True, CurrentTime);
    XTestFakeButtonEvent (proxy.display, button, False, CurrentTime);
    XFlush (proxy.display);
}

/* Scrolling comes without a position: use where the icon was last clicked,
 * or before any click, the X pointer. */
static void
scroll_icon (TrayIcon *icon,
             guint     button,
             gint      steps)
{
    gint i;

    if (icon->has_position)
    {
        put_icon_at (icon, icon->last_x, icon->last_y);
    }
    else
    {
        Window root_return, child_return;
        gint root_x, root_y, win_x, win_y;
        guint mask;

        if (XQueryPointer (proxy.display, proxy.root, &root_return, &child_return,
                           &root_x, &root_y, &win_x, &win_y, &mask))
            put_icon_at (icon, root_x, root_y);
    }

    for (i = 0; i < steps; i++)
    {
        XTestFakeButtonEvent (proxy.display, button, True, CurrentTime);
        XTestFakeButtonEvent (proxy.display, button, False, CurrentTime);
    }
    XFlush (proxy.display);
}

static void
handle_method_call (GDBusConnection       *connection,
                    const gchar           *sender,
                    const gchar           *object_path,
                    const gchar           *interface_name,
                    const gchar           *method_name,
                    GVariant              *parameters,
                    GDBusMethodInvocation *invocation,
                    gpointer               user_data)
{
    TrayIcon *icon = user_data;

    if (g_log_writer_default_would_drop (G_LOG_LEVEL_DEBUG, G_LOG_DOMAIN) == FALSE)
    {
        g_autofree gchar *args = g_variant_print (parameters, FALSE);
        g_debug ("%s on '%s': %s", method_name, icon->sni_id, args);
    }

    if (g_strcmp0 (method_name, "Scroll") == 0)
    {
        gint delta;
        const gchar *orientation;
        guint button;

        g_variant_get (parameters, "(i&s)", &delta, &orientation);

        if (g_ascii_strcasecmp (orientation, "horizontal") == 0)
            button = delta > 0 ? 7 : 6;
        else
            button = delta > 0 ? 5 : 4;

        scroll_icon (icon, button, MAX (1, ABS (delta) / 120));
    }
    else
    {
        gint x, y;
        guint button;

        g_variant_get (parameters, "(ii)", &x, &y);

        if (g_strcmp0 (method_name, "Activate") == 0)
            button = Button1;
        else if (g_strcmp0 (method_name, "SecondaryActivate") == 0)
            button = Button2;
        else
            button = Button3;

        click_icon (icon, x, y, button);
    }

    g_dbus_method_invocation_return_value (invocation, NULL);
}

static GVariant *
build_pixmaps (TrayIcon *icon)
{
    GVariantBuilder builder;

    g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(iiay)"));

    if (icon->pixels)
    {
        g_variant_builder_add (&builder, "(ii@ay)",
                               icon->pixels_size, icon->pixels_size,
                               g_variant_new_from_bytes (G_VARIANT_TYPE_BYTESTRING,
                                                         icon->pixels, TRUE));
    }

    return g_variant_builder_end (&builder);
}

static GVariant *
handle_get_property (GDBusConnection  *connection,
                     const gchar      *sender,
                     const gchar      *object_path,
                     const gchar      *interface_name,
                     const gchar      *property_name,
                     GError          **error,
                     gpointer          user_data)
{
    TrayIcon *icon = user_data;

    if (g_strcmp0 (property_name, "Category") == 0)
        return g_variant_new_string ("ApplicationStatus");
    if (g_strcmp0 (property_name, "Id") == 0)
        return g_variant_new_string (icon->sni_id);
    if (g_strcmp0 (property_name, "Title") == 0)
        return g_variant_new_string (icon->title);
    if (g_strcmp0 (property_name, "Status") == 0)
        return g_variant_new_string (get_status (icon));
    if (g_strcmp0 (property_name, "WindowId") == 0)
        return g_variant_new_uint32 (0);
    if (g_strcmp0 (property_name, "IconPixmap") == 0)
        return build_pixmaps (icon);
    if (g_strcmp0 (property_name, "OverlayIconPixmap") == 0 ||
        g_strcmp0 (property_name, "AttentionIconPixmap") == 0)
        return g_variant_new_array (G_VARIANT_TYPE ("(iiay)"), NULL, 0);
    if (g_strcmp0 (property_name, "ToolTip") == 0)
        return g_variant_new ("(s@a(iiay)ss)", "",
                              g_variant_new_array (G_VARIANT_TYPE ("(iiay)"), NULL, 0),
                              icon->title, "");
    if (g_strcmp0 (property_name, "ItemIsMenu") == 0)
        return g_variant_new_boolean (FALSE);

    /* IconName, OverlayIconName, AttentionIconName, AttentionMovieName */
    return g_variant_new_string ("");
}

static const GDBusInterfaceVTable item_vtable = {
    .method_call = handle_method_call,
    .get_property = handle_get_property,
};

static void
register_with_watcher (TrayIcon *icon)
{
    if (!proxy.watcher_present || icon->registration_id == 0)
        return;

    g_dbus_connection_call (icon->bus, WATCHER_NAME, WATCHER_PATH, WATCHER_INTERFACE,
                            "RegisterStatusNotifierItem",
                            g_variant_new ("(s)", icon->path),
                            NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

static void
tray_icon_free (TrayIcon *icon)
{
    g_clear_handle_id (&icon->capture_id, g_source_remove);
    g_clear_handle_id (&icon->park_id, g_source_remove);

    if (icon->registration_id)
        g_dbus_connection_unregister_object (icon->bus, icon->registration_id);
    if (icon->bus)
    {
        g_dbus_connection_close_sync (icon->bus, NULL, NULL);
        g_object_unref (icon->bus);
    }

    trap_errors ();
    if (icon->damage)
        XDamageDestroy (proxy.display, icon->damage);
    /* Destroying the container would destroy an icon that is still in it
     * (the save set only helps when this program's connection closes), so
     * give the icon back to the root window first, unmapped. The
     * application docks it again when a tray manager comes back. */
    /* Given back to the root window only if it is still in our container:
     * another tray (that took over the selection) may have it by now */
    if (icon->embedded)
    {
        Window root_ret, parent = None, *children = NULL;
        unsigned int n_children = 0;

        XGrabServer (proxy.display);
        if (XQueryTree (proxy.display, icon->icon, &root_ret, &parent,
                        &children, &n_children) &&
            parent == icon->container)
        {
            XUnmapWindow (proxy.display, icon->icon);
            XReparentWindow (proxy.display, icon->icon, proxy.root, 0, 0);
        }
        if (children)
            XFree (children);
        XUngrabServer (proxy.display);
    }

    /* Out of the save set whatever its parent: the server maps the save
     * set's windows when we go, our inferiors or not */
    XRemoveFromSaveSet (proxy.display, icon->icon);
    XDestroyWindow (proxy.display, icon->container);
    untrap_errors ();

    g_clear_pointer (&icon->pixels, g_bytes_unref);
    g_free (icon->sni_id);
    g_free (icon->title);
    g_free (icon->path);
    g_free (icon);
}

static GDBusConnection *
new_bus_connection (GError **error)
{
    g_autofree gchar *address = g_dbus_address_get_for_bus_sync (G_BUS_TYPE_SESSION, NULL, error);

    if (address == NULL)
        return NULL;

    return g_dbus_connection_new_for_address_sync (address,
                                                   G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                   G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
                                                   NULL, NULL, error);
}

static void
send_xembed_message (Window window,
                     glong  message,
                     glong  detail,
                     glong  data1,
                     glong  data2)
{
    XEvent event = { 0 };

    event.xclient.type = ClientMessage;
    event.xclient.window = window;
    event.xclient.message_type = proxy.xembed;
    event.xclient.format = 32;
    event.xclient.data.l[0] = CurrentTime;
    event.xclient.data.l[1] = message;
    event.xclient.data.l[2] = detail;
    event.xclient.data.l[3] = data1;
    event.xclient.data.l[4] = data2;

    /* The caller traps errors */
    XSendEvent (proxy.display, window, False, NoEventMask, &event);
}

static void
dock_icon (Window window)
{
    XSetWindowAttributes attrs = { 0 };
    XWindowAttributes window_attrs;
    TrayIcon *icon;
    gulong opacity = 0;
    gboolean wants_mapped;
    GError *error = NULL;

    if (g_hash_table_contains (proxy.icons, GUINT_TO_POINTER (window)))
        return;

    trap_errors ();
    if (!XGetWindowAttributes (proxy.display, window, &window_attrs) || untrap_errors ())
        return;

    /* Select the icon's events before reading _XEMBED_INFO, so a change
     * in between isn't missed. */
    trap_errors ();
    XSelectInput (proxy.display, window, StructureNotifyMask | PropertyChangeMask);
    untrap_errors ();

    wants_mapped = get_xembed_mapped (window);

    icon = g_new0 (TrayIcon, 1);
    icon->icon = window;
    icon->id = ++proxy.next_id;
    icon->size = ICON_SIZE * get_xwayland_scale ();
    icon->path = g_strdup_printf (ITEM_PATH_PREFIX "%u", icon->id);

    attrs.override_redirect = True;
    attrs.background_pixel = 0;
    attrs.border_pixel = 0;
    attrs.colormap = proxy.argb_colormap;
    attrs.event_mask = SubstructureNotifyMask;

    icon->container = XCreateWindow (proxy.display, proxy.root,
                                     PARK_OFFSET, PARK_OFFSET,
                                     icon->size, icon->size, 0,
                                     32, InputOutput, proxy.argb_visual,
                                     CWOverrideRedirect | CWBackPixel | CWBorderPixel |
                                     CWColormap | CWEventMask,
                                     &attrs);

    /* The container must never show, even while it's under a click. */
    XChangeProperty (proxy.display, icon->container, proxy.opacity, XA_CARDINAL, 32,
                     PropModeReplace, (guchar *) &opacity, 1);
    XCompositeRedirectWindow (proxy.display, icon->container, CompositeRedirectAutomatic);
    XMapWindow (proxy.display, icon->container);

    trap_errors ();
    /* If this program goes away, the icon goes back to the root window
     * instead of being destroyed with its container. */
    XAddToSaveSet (proxy.display, window);
    XReparentWindow (proxy.display, window, icon->container, 0, 0);
    icon->embedded = TRUE;
    XResizeWindow (proxy.display, window, icon->size, icon->size);
    send_xembed_message (window, XEMBED_EMBEDDED_NOTIFY, 0, icon->container, 0);
    /* XEmbed: the embedder maps the client only if it asks to be mapped */
    if (wants_mapped)
        XMapWindow (proxy.display, window);
    else
        XUnmapWindow (proxy.display, window);
    icon->mapped = wants_mapped;
    icon->damage = XDamageCreate (proxy.display, window, XDamageReportNonEmpty);

    if (untrap_errors ())
    {
        g_debug ("Icon window 0x%lx went away while docking", window);
        tray_icon_free (icon);
        return;
    }

    read_names (icon);

    icon->bus = new_bus_connection (&error);
    if (icon->bus == NULL)
    {
        g_warning ("Could not connect tray icon '%s' to the session bus: %s",
                   icon->sni_id, error->message);
        g_clear_error (&error);
        tray_icon_free (icon);
        return;
    }

    icon->registration_id = g_dbus_connection_register_object (icon->bus, icon->path,
                                                               proxy.node_info->interfaces[0],
                                                               &item_vtable, icon, NULL,
                                                               &error);
    if (error)
    {
        g_warning ("Could not export tray icon '%s': %s", icon->sni_id, error->message);
        g_clear_error (&error);
    }

    g_hash_table_insert (proxy.icons, GUINT_TO_POINTER (window), icon);
    g_debug ("Docked tray icon 0x%lx ('%s') as %s", window, icon->sni_id, icon->path);

    queue_capture (icon);
    register_with_watcher (icon);
}

static void
undock_icon (Window window)
{
    TrayIcon *icon = g_hash_table_lookup (proxy.icons, GUINT_TO_POINTER (window));

    if (icon == NULL)
        return;

    g_debug ("Tray icon 0x%lx ('%s') went away", window, icon->sni_id);

    /* It's destroyed or in another window now: leave it alone. */
    icon->embedded = FALSE;

    /* Closing the icon's connection makes the watcher drop the item. */
    g_hash_table_remove (proxy.icons, GUINT_TO_POINTER (window));
}

static TrayIcon *
find_icon_by_damage (Damage damage)
{
    GHashTableIter iter;
    TrayIcon *icon;

    g_hash_table_iter_init (&iter, proxy.icons);
    while (g_hash_table_iter_next (&iter, NULL, (gpointer *) &icon))
    {
        if (icon->damage == damage)
            return icon;
    }

    return NULL;
}

static void
handle_x_event (XEvent *event)
{
    if (event->type == proxy.damage_event_base + XDamageNotify)
    {
        XDamageNotifyEvent *damage_event = (XDamageNotifyEvent *) event;
        TrayIcon *icon = find_icon_by_damage (damage_event->damage);

        trap_errors ();
        XDamageSubtract (proxy.display, damage_event->damage, None, None);
        untrap_errors ();

        if (icon)
            queue_capture (icon);
        return;
    }

    switch (event->type)
    {
        case ClientMessage:
            if (event->xclient.message_type == proxy.tray_opcode &&
                event->xclient.data.l[1] == SYSTEM_TRAY_REQUEST_DOCK)
            {
                dock_icon ((Window) event->xclient.data.l[2]);
            }
            break;

        case DestroyNotify:
            undock_icon (event->xdestroywindow.window);
            break;

        case MapNotify:
        case UnmapNotify:
            {
                Window window = event->type == MapNotify ? event->xmap.window
                                                         : event->xunmap.window;
                TrayIcon *icon = g_hash_table_lookup (proxy.icons, GUINT_TO_POINTER (window));

                if (icon)
                    set_icon_mapped (icon, event->type == MapNotify);
            }
            break;

        case ReparentNotify:
            {
                TrayIcon *icon = g_hash_table_lookup (proxy.icons,
                                                      GUINT_TO_POINTER (event->xreparent.window));

                if (icon && event->xreparent.parent != icon->container)
                    undock_icon (event->xreparent.window);
            }
            break;

        case PropertyNotify:
            {
                TrayIcon *icon = g_hash_table_lookup (proxy.icons,
                                                      GUINT_TO_POINTER (event->xproperty.window));

                if (icon && event->xproperty.atom == proxy.xembed_info)
                {
                    apply_xembed_info (icon);
                }
                else if (icon && (event->xproperty.atom == proxy.net_wm_name ||
                                  event->xproperty.atom == XA_WM_NAME))
                {
                    g_free (icon->sni_id);
                    g_free (icon->title);
                    read_names (icon);
                    emit_item_signal (icon, "NewTitle");
                    emit_item_signal (icon, "NewToolTip");
                }
            }
            break;

        case SelectionClear:
            if (event->xselectionclear.selection == proxy.tray_selection)
            {
                g_message ("Another program took over the X11 system tray, exiting");
                g_main_loop_quit (proxy.loop);
            }
            break;

        default:
            break;
    }
}

/* Xlib reads events into its own queue whenever it waits for a reply
 * (XSync, XGetImage...), so the connection being readable isn't enough:
 * also check that queue on every main loop iteration, as GDK does. An
 * event left there would hold back the ones after it for good (Damage
 * only reports again once the last report is subtracted). */
typedef struct
{
    GSource source;
    gpointer fd_tag;
} XSource;

static gboolean
x_source_prepare (GSource *source,
                  gint    *timeout)
{
    *timeout = -1;
    return XEventsQueued (proxy.display, QueuedAlready) > 0;
}

static gboolean
x_source_check (GSource *source)
{
    XSource *x_source = (XSource *) source;

    return (g_source_query_unix_fd (source, x_source->fd_tag) & G_IO_IN) ||
           XEventsQueued (proxy.display, QueuedAlready) > 0;
}

static gboolean
x_source_dispatch (GSource     *source,
                   GSourceFunc  callback,
                   gpointer     user_data)
{
    while (XPending (proxy.display))
    {
        XEvent event;

        XNextEvent (proxy.display, &event);
        handle_x_event (&event);
    }

    return G_SOURCE_CONTINUE;
}

static GSourceFuncs x_source_funcs = {
    .prepare = x_source_prepare,
    .check = x_source_check,
    .dispatch = x_source_dispatch,
};

static void
add_x_source (void)
{
    GSource *source = g_source_new (&x_source_funcs, sizeof (XSource));
    XSource *x_source = (XSource *) source;

    x_source->fd_tag = g_source_add_unix_fd (source, ConnectionNumber (proxy.display), G_IO_IN);
    g_source_set_name (source, "X events");
    g_source_attach (source, NULL);
    g_source_unref (source);
}

static Time
get_server_time (void)
{
    XEvent event;
    guchar dummy = 0;

    XSelectInput (proxy.display, proxy.manager, PropertyChangeMask);
    XChangeProperty (proxy.display, proxy.manager, proxy.tray_orientation, XA_CARDINAL, 32,
                     PropModeAppend, &dummy, 0);
    XWindowEvent (proxy.display, proxy.manager, PropertyChangeMask, &event);

    return event.xproperty.time;
}

static gboolean
become_tray_manager (void)
{
    XVisualInfo visual_info;
    XEvent event = { 0 };
    gulong visual_id, orientation = 0, icon_size, padding = 0;
    g_autofree gchar *selection_name = NULL;
    Time timestamp;

    selection_name = g_strdup_printf ("_NET_SYSTEM_TRAY_S%d", proxy.screen);
    proxy.tray_selection = XInternAtom (proxy.display, selection_name, False);

    if (XGetSelectionOwner (proxy.display, proxy.tray_selection) != None)
    {
        g_message ("The X11 system tray is already managed, nothing to do");
        return FALSE;
    }

    if (!XMatchVisualInfo (proxy.display, proxy.screen, 32, TrueColor, &visual_info))
    {
        g_warning ("No 32-bit visual on the X screen");
        return FALSE;
    }

    proxy.argb_visual = visual_info.visual;
    proxy.argb_colormap = XCreateColormap (proxy.display, proxy.root, proxy.argb_visual, AllocNone);

    proxy.manager = XCreateSimpleWindow (proxy.display, proxy.root, -1, -1, 1, 1, 0, 0, 0);

    /* Icons draw with alpha in this visual. */
    visual_id = XVisualIDFromVisual (proxy.argb_visual);
    XChangeProperty (proxy.display, proxy.manager, proxy.tray_visual, XA_VISUALID, 32,
                     PropModeReplace, (guchar *) &visual_id, 1);
    XChangeProperty (proxy.display, proxy.manager, proxy.tray_orientation, XA_CARDINAL, 32,
                     PropModeReplace, (guchar *) &orientation, 1);

    /* Without these, GTK draws its icons at 16 pixels in the corner of
     * the window it gets. */
    icon_size = ICON_SIZE * get_xwayland_scale ();
    XChangeProperty (proxy.display, proxy.manager,
                     XInternAtom (proxy.display, "_NET_SYSTEM_TRAY_ICON_SIZE", False),
                     XA_CARDINAL, 32, PropModeReplace, (guchar *) &icon_size, 1);
    XChangeProperty (proxy.display, proxy.manager,
                     XInternAtom (proxy.display, "_NET_SYSTEM_TRAY_PADDING", False),
                     XA_CARDINAL, 32, PropModeReplace, (guchar *) &padding, 1);

    timestamp = get_server_time ();
    XSetSelectionOwner (proxy.display, proxy.tray_selection, proxy.manager, timestamp);

    if (XGetSelectionOwner (proxy.display, proxy.tray_selection) != proxy.manager)
    {
        g_warning ("Could not take the X11 system tray");
        return FALSE;
    }

    XSelectInput (proxy.display, proxy.manager, StructureNotifyMask);

    event.xclient.type = ClientMessage;
    event.xclient.window = proxy.root;
    event.xclient.message_type = proxy.manager_atom;
    event.xclient.format = 32;
    event.xclient.data.l[0] = timestamp;
    event.xclient.data.l[1] = proxy.tray_selection;
    event.xclient.data.l[2] = proxy.manager;
    XSendEvent (proxy.display, proxy.root, False, StructureNotifyMask, &event);
    XFlush (proxy.display);

    return TRUE;
}

static void
watcher_appeared (GDBusConnection *connection,
                  const gchar     *name,
                  const gchar     *name_owner,
                  gpointer         user_data)
{
    GHashTableIter iter;
    TrayIcon *icon;

    proxy.watcher_present = TRUE;

    g_hash_table_iter_init (&iter, proxy.icons);
    while (g_hash_table_iter_next (&iter, NULL, (gpointer *) &icon))
        register_with_watcher (icon);
}

static void
watcher_vanished (GDBusConnection *connection,
                  const gchar     *name,
                  gpointer         user_data)
{
    proxy.watcher_present = FALSE;
}

/* The session starts this with the panel and waits for it to register,
 * like xapp-sn-watcher does through GtkApplication. */
static void
handle_session_signal (GDBusConnection *connection,
                       const gchar     *sender_name,
                       const gchar     *object_path,
                       const gchar     *interface_name,
                       const gchar     *signal_name,
                       GVariant        *parameters,
                       gpointer         user_data)
{
    if (g_strcmp0 (signal_name, "QueryEndSession") == 0 ||
        g_strcmp0 (signal_name, "EndSession") == 0)
    {
        g_dbus_connection_call (connection, "org.gnome.SessionManager", object_path,
                                "org.gnome.SessionManager.ClientPrivate",
                                "EndSessionResponse", g_variant_new ("(bs)", TRUE, ""),
                                NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
    }

    if (g_strcmp0 (signal_name, "EndSession") == 0 ||
        g_strcmp0 (signal_name, "Stop") == 0)
    {
        g_main_loop_quit (proxy.loop);
    }
}

static void
register_with_session (const gchar *startup_id)
{
    g_autoptr(GVariant) result = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *client_path;

    result = g_dbus_connection_call_sync (proxy.bus,
                                          "org.gnome.SessionManager",
                                          "/org/gnome/SessionManager",
                                          "org.gnome.SessionManager",
                                          "RegisterClient",
                                          g_variant_new ("(ss)", "org.x.XEmbedSniProxy",
                                                         startup_id ? startup_id : ""),
                                          G_VARIANT_TYPE ("(o)"),
                                          G_DBUS_CALL_FLAGS_NONE, -1, NULL, &error);

    if (result == NULL)
    {
        g_debug ("Not registered with a session manager: %s", error->message);
        return;
    }

    g_variant_get (result, "(&o)", &client_path);
    g_dbus_connection_signal_subscribe (proxy.bus, "org.gnome.SessionManager",
                                        "org.gnome.SessionManager.ClientPrivate",
                                        NULL, client_path, NULL,
                                        G_DBUS_SIGNAL_FLAGS_NONE,
                                        handle_session_signal, NULL, NULL);
}

/* Runs only where xapp-sn-watcher runs (it shows the items), so other
 * desktops' own XEmbed bridges keep the tray. Same check as the watcher's. */
static gboolean
desktop_enabled (void)
{
    GSettingsSchemaSource *source = g_settings_schema_source_get_default ();
    g_autoptr(GSettingsSchema) schema = NULL;
    g_autoptr(GSettings) settings = NULL;
    g_auto(GStrv) desktops = NULL;
    const gchar *current_desktop = g_getenv ("XDG_CURRENT_DESKTOP");

    if (current_desktop == NULL)
        return TRUE;

    schema = source ? g_settings_schema_source_lookup (source, STATUS_ICON_SCHEMA, TRUE) : NULL;
    if (schema == NULL || !g_settings_schema_has_key (schema, ENABLED_DESKTOPS_KEY))
        return FALSE;

    settings = g_settings_new_full (schema, NULL, NULL);
    desktops = g_settings_get_strv (settings, ENABLED_DESKTOPS_KEY);

    return g_strv_contains ((const gchar * const *) desktops, current_desktop);
}

static gboolean
handle_signal (gpointer user_data)
{
    g_main_loop_quit (proxy.loop);
    return G_SOURCE_REMOVE;
}

int
main (int    argc,
      char **argv)
{
    gint event_base, error_base, major = 2, minor = 2;
    GError *error = NULL;
    g_autofree gchar *startup_id = g_strdup (g_getenv ("DESKTOP_AUTOSTART_ID"));

    /* Not for anything started from here; and before GDBus starts threads. */
    g_unsetenv ("DESKTOP_AUTOSTART_ID");

    if (g_strcmp0 (g_getenv ("XDG_SESSION_TYPE"), "wayland") != 0)
    {
        g_debug ("Not a Wayland session; the desktop manages the X11 tray itself");
        return 0;
    }

    if (!desktop_enabled ())
    {
        g_debug ("xapp-sn-watcher doesn't run in this desktop; leaving the X11 tray alone");
        return 0;
    }

    proxy.display = XOpenDisplay (NULL);
    if (proxy.display == NULL)
    {
        g_message ("No X display (Xwayland) to manage a tray on");
        return 0;
    }

    XSetErrorHandler (handle_x_error);

    if (!XCompositeQueryExtension (proxy.display, &event_base, &error_base) ||
        !XDamageQueryExtension (proxy.display, &proxy.damage_event_base, &error_base) ||
        !XTestQueryExtension (proxy.display, &event_base, &error_base, &major, &minor))
    {
        g_warning ("Xwayland lacks Composite, Damage or XTEST");
        return 1;
    }

    proxy.screen = DefaultScreen (proxy.display);
    proxy.root = RootWindow (proxy.display, proxy.screen);
    proxy.tray_opcode = XInternAtom (proxy.display, "_NET_SYSTEM_TRAY_OPCODE", False);
    proxy.tray_visual = XInternAtom (proxy.display, "_NET_SYSTEM_TRAY_VISUAL", False);
    proxy.tray_orientation = XInternAtom (proxy.display, "_NET_SYSTEM_TRAY_ORIENTATION", False);
    proxy.manager_atom = XInternAtom (proxy.display, "MANAGER", False);
    proxy.xembed = XInternAtom (proxy.display, "_XEMBED", False);
    proxy.xembed_info = XInternAtom (proxy.display, "_XEMBED_INFO", False);
    proxy.net_wm_name = XInternAtom (proxy.display, "_NET_WM_NAME", False);
    proxy.net_wm_pid = XInternAtom (proxy.display, "_NET_WM_PID", False);
    proxy.utf8_string = XInternAtom (proxy.display, "UTF8_STRING", False);
    proxy.opacity = XInternAtom (proxy.display, "_NET_WM_WINDOW_OPACITY", False);

    proxy.bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
    if (proxy.bus == NULL)
    {
        g_warning ("No session bus: %s", error->message);
        g_error_free (error);
        return 1;
    }

    proxy.node_info = g_dbus_node_info_new_for_xml (item_xml, NULL);
    proxy.icons = g_hash_table_new_full (NULL, NULL, NULL, (GDestroyNotify) tray_icon_free);
    proxy.loop = g_main_loop_new (NULL, FALSE);

    register_with_session (startup_id);

    if (!become_tray_manager ())
        return 0;

    g_bus_watch_name_on_connection (proxy.bus, WATCHER_NAME, G_BUS_NAME_WATCHER_FLAGS_NONE,
                                    watcher_appeared, watcher_vanished, NULL, NULL);

    add_x_source ();
    g_unix_signal_add (SIGTERM, handle_signal, NULL);
    g_unix_signal_add (SIGINT, handle_signal, NULL);

    g_main_loop_run (proxy.loop);

    g_hash_table_destroy (proxy.icons);
    XCloseDisplay (proxy.display);

    return 0;
}
