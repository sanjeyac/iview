/* iview - visualizzatore di immagini minimale (GTK 4) */
#include <gtk/gtk.h>
#include <math.h>
#include <string.h>

#define THUMB_SIZE 80
#define ZOOM_STEP  1.2
#define ZOOM_MIN   0.02
#define ZOOM_MAX   64.0
#define PAN_STEP   60.0

/* ---------- decodifica ---------- */

static GdkTexture *texture_from_pixbuf(GdkPixbuf *pb)
{
    GBytes *bytes = gdk_pixbuf_read_pixel_bytes(pb);
    GdkTexture *tex = gdk_memory_texture_new(
        gdk_pixbuf_get_width(pb), gdk_pixbuf_get_height(pb),
        gdk_pixbuf_get_has_alpha(pb) ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8,
        bytes, gdk_pixbuf_get_rowstride(pb));
    g_bytes_unref(bytes);
    return tex;
}

/* size > 0: miniatura che sta in size x size; size == 0: immagine intera */
static void decode_thread(GTask *task, gpointer src, gpointer path, GCancellable *c)
{
    (void)src; (void)c;
    if (g_task_return_error_if_cancelled(task))
        return;

    int size = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(task), "size"));
    GError *err = NULL;
    GdkPixbuf *pb = size
        ? gdk_pixbuf_new_from_file_at_scale(path, size, size, TRUE, &err)
        : gdk_pixbuf_new_from_file(path, &err);
    if (!pb) {
        g_task_return_error(task, err);
        return;
    }
    GdkPixbuf *oriented = gdk_pixbuf_apply_embedded_orientation(pb);
    g_object_unref(pb);
    g_task_return_pointer(task, texture_from_pixbuf(oriented), g_object_unref);
    g_object_unref(oriented);
}

static void decode_async(const char *path, int size, int priority,
                         GCancellable *cancel, GAsyncReadyCallback done, gpointer data)
{
    GTask *task = g_task_new(NULL, cancel, done, data);
    g_task_set_task_data(task, g_strdup(path), g_free);
    g_task_set_priority(task, priority);
    g_object_set_data(G_OBJECT(task), "size", GINT_TO_POINTER(size));
    g_task_run_in_thread(task, decode_thread);
    g_object_unref(task);
}

/* ---------- voce della cartella ---------- */

#define IV_TYPE_ITEM (iv_item_get_type())
G_DECLARE_FINAL_TYPE(IvItem, iv_item, IV, ITEM, GObject)

struct _IvItem {
    GObject parent;
    char *path;
    GdkPaintable *thumb;
    gboolean requested;
    guint idx;                /* posizione nell'elenco */
    GdkTexture *big;          /* miniatura grande, solo per la griglia */
    GCancellable *big_cancel;
    gboolean big_req;
};
G_DEFINE_TYPE(IvItem, iv_item, G_TYPE_OBJECT)

static GtkWidget *grid_widget;   /* da ridisegnare quando arriva una miniatura */

static void item_drop_big(IvItem *it)
{
    if (it->big_cancel) {
        g_cancellable_cancel(it->big_cancel);
        g_clear_object(&it->big_cancel);
    }
    g_clear_object(&it->big);
    it->big_req = FALSE;
}

static GParamSpec *prop_thumb;

static void iv_item_get_property(GObject *o, guint id, GValue *v, GParamSpec *p)
{
    (void)id; (void)p;
    g_value_set_object(v, IV_ITEM(o)->thumb);
}

static void iv_item_finalize(GObject *o)
{
    IvItem *it = IV_ITEM(o);
    g_free(it->path);
    g_clear_object(&it->thumb);
    item_drop_big(it);
    G_OBJECT_CLASS(iv_item_parent_class)->finalize(o);
}

static void iv_item_class_init(IvItemClass *k)
{
    GObjectClass *o = G_OBJECT_CLASS(k);
    o->get_property = iv_item_get_property;
    o->finalize = iv_item_finalize;
    prop_thumb = g_param_spec_object("thumb", NULL, NULL, GDK_TYPE_PAINTABLE,
                                     G_PARAM_READABLE);
    g_object_class_install_property(o, 1, prop_thumb);
}

static void iv_item_init(IvItem *it) { (void)it; }

static void thumb_done(GObject *src, GAsyncResult *res, gpointer data)
{
    (void)src;
    IvItem *it = data;
    GdkTexture *tex = g_task_propagate_pointer(G_TASK(res), NULL);
    if (tex) {
        it->thumb = GDK_PAINTABLE(tex);
        g_object_notify_by_pspec(G_OBJECT(it), prop_thumb);
        if (grid_widget)
            gtk_widget_queue_draw(grid_widget);
    }
    g_object_unref(it);
}

/* le miniature si decodificano solo quando servono (visibili) */
static void item_request_thumb(IvItem *it)
{
    if (it->requested)
        return;
    it->requested = TRUE;
    decode_async(it->path, THUMB_SIZE * 2, G_PRIORITY_LOW, NULL,
                 thumb_done, g_object_ref(it));
}

/* ---------- area immagine con pan e zoom ---------- */

#define IV_TYPE_VIEW (iv_view_get_type())
G_DECLARE_FINAL_TYPE(IvView, iv_view, IV, VIEW, GtkWidget)

struct _IvView {
    GtkWidget parent;
    GdkTexture *tex;
    gboolean fit;
    double zoom;          /* usato solo se !fit; 1 = pixel reali */
    double px, py;        /* spostamento del centro immagine */
    double mx, my;        /* ultima posizione del puntatore */
    double drag_x, drag_y;
    double pinch_zoom;
};
G_DEFINE_TYPE(IvView, iv_view, GTK_TYPE_WIDGET)

static guint sig_zoomed;

/* dimensione dell'immagine in coordinate logiche a zoom 1 */
static void view_image_size(IvView *v, double *w, double *h)
{
    GtkNative *native = gtk_widget_get_native(GTK_WIDGET(v));
    double s = native ? gdk_surface_get_scale(gtk_native_get_surface(native)) : 1;
    *w = gdk_texture_get_width(v->tex) / s;
    *h = gdk_texture_get_height(v->tex) / s;
}

static double view_zoom(IvView *v)
{
    if (!v->tex || !v->fit)
        return v->zoom;
    double w, h;
    view_image_size(v, &w, &h);
    double z = MIN(gtk_widget_get_width(GTK_WIDGET(v)) / w,
                   gtk_widget_get_height(GTK_WIDGET(v)) / h);
    return MIN(z, 1.0);   /* le immagini piccole non vengono ingrandite */
}

/* l'immagine resta centrata se più piccola della finestra, altrimenti
 * non si può trascinare oltre i bordi */
static void view_clamp(IvView *v)
{
    if (!v->tex)
        return;
    double w, h, z = view_zoom(v);
    view_image_size(v, &w, &h);
    double lx = MAX(0, (w * z - gtk_widget_get_width(GTK_WIDGET(v))) / 2);
    double ly = MAX(0, (h * z - gtk_widget_get_height(GTK_WIDGET(v))) / 2);
    v->px = CLAMP(v->px, -lx, lx);
    v->py = CLAMP(v->py, -ly, ly);
}

static void view_changed(IvView *v)
{
    view_clamp(v);
    gtk_widget_queue_draw(GTK_WIDGET(v));
    g_signal_emit(v, sig_zoomed, 0);
}

/* zoom mantenendo fermo il punto (x, y) del widget */
static void view_zoom_at(IvView *v, double z, double x, double y)
{
    if (!v->tex)
        return;
    double old = view_zoom(v);
    z = CLAMP(z, ZOOM_MIN, ZOOM_MAX);
    x -= gtk_widget_get_width(GTK_WIDGET(v)) / 2.0;
    y -= gtk_widget_get_height(GTK_WIDGET(v)) / 2.0;
    v->px = x - (x - v->px) * z / old;
    v->py = y - (y - v->py) * z / old;
    v->zoom = z;
    v->fit = FALSE;
    view_changed(v);
}

static void view_zoom_center(IvView *v, double z)
{
    view_zoom_at(v, z, gtk_widget_get_width(GTK_WIDGET(v)) / 2.0,
                 gtk_widget_get_height(GTK_WIDGET(v)) / 2.0);
}

static void view_fit(IvView *v)
{
    v->fit = TRUE;
    v->px = v->py = 0;
    view_changed(v);
}

static void view_pan(IvView *v, double dx, double dy)
{
    v->px += dx;
    v->py += dy;
    view_changed(v);
}

static void view_set_texture(IvView *v, GdkTexture *tex)
{
    g_set_object(&v->tex, tex);
    view_fit(v);
}

static void view_snapshot(GtkWidget *widget, GtkSnapshot *snap)
{
    IvView *v = IV_VIEW(widget);
    if (!v->tex)
        return;

    int ww = gtk_widget_get_width(widget), wh = gtk_widget_get_height(widget);
    double w, h, z = view_zoom(v);
    view_image_size(v, &w, &h);
    w *= z;
    h *= z;

    graphene_rect_t area = GRAPHENE_RECT_INIT(0, 0, ww, wh);
    graphene_rect_t img = GRAPHENE_RECT_INIT((ww - w) / 2 + v->px,
                                             (wh - h) / 2 + v->py, w, h);
    gtk_snapshot_push_clip(snap, &area);
    gtk_snapshot_append_scaled_texture(snap, v->tex,
        z < 1 ? GSK_SCALING_FILTER_TRILINEAR :
        z < 4 ? GSK_SCALING_FILTER_LINEAR : GSK_SCALING_FILTER_NEAREST, &img);
    gtk_snapshot_pop(snap);
}

static void view_size_allocate(GtkWidget *w, int width, int height, int baseline)
{
    (void)width; (void)height; (void)baseline;
    view_clamp(IV_VIEW(w));
}

static void on_motion(GtkEventControllerMotion *c, double x, double y, IvView *v)
{
    (void)c;
    v->mx = x;
    v->my = y;
}

static gboolean on_wheel(GtkEventControllerScroll *c, double dx, double dy, IvView *v)
{
    (void)dx;
    if (gtk_event_controller_scroll_get_unit(c) == GDK_SCROLL_UNIT_SURFACE)
        dy /= 50;   /* touchpad: delta in pixel */
    view_zoom_at(v, view_zoom(v) * pow(ZOOM_STEP, -dy), v->mx, v->my);
    return TRUE;
}

static void on_drag_begin(GtkGestureDrag *g, double x, double y, IvView *v)
{
    (void)g; (void)x; (void)y;
    v->drag_x = v->px;
    v->drag_y = v->py;
    gtk_widget_set_cursor_from_name(GTK_WIDGET(v), "grabbing");
}

static void on_drag_update(GtkGestureDrag *g, double dx, double dy, IvView *v)
{
    (void)g;
    v->px = v->drag_x + dx;
    v->py = v->drag_y + dy;
    view_changed(v);
}

static void on_drag_end(GtkGestureDrag *g, double dx, double dy, IvView *v)
{
    (void)g; (void)dx; (void)dy;
    gtk_widget_set_cursor(GTK_WIDGET(v), NULL);
}

static void on_pinch_begin(GtkGesture *g, GdkEventSequence *s, IvView *v)
{
    (void)g; (void)s;
    v->pinch_zoom = view_zoom(v);
}

static void on_pinch(GtkGestureZoom *g, double scale, IvView *v)
{
    double x, y;
    if (gtk_gesture_get_bounding_box_center(GTK_GESTURE(g), &x, &y))
        view_zoom_at(v, v->pinch_zoom * scale, x, y);
}

static void view_dispose(GObject *o)
{
    g_clear_object(&IV_VIEW(o)->tex);
    G_OBJECT_CLASS(iv_view_parent_class)->dispose(o);
}

static void iv_view_class_init(IvViewClass *k)
{
    G_OBJECT_CLASS(k)->dispose = view_dispose;
    GTK_WIDGET_CLASS(k)->snapshot = view_snapshot;
    GTK_WIDGET_CLASS(k)->size_allocate = view_size_allocate;
    sig_zoomed = g_signal_new("zoomed", IV_TYPE_VIEW, G_SIGNAL_RUN_LAST, 0,
                              NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void iv_view_init(IvView *v)
{
    GtkWidget *w = GTK_WIDGET(v);
    v->fit = TRUE;
    v->zoom = 1;

    GtkEventController *motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "motion", G_CALLBACK(on_motion), v);
    gtk_widget_add_controller(w, motion);

    GtkEventController *wheel =
        gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    g_signal_connect(wheel, "scroll", G_CALLBACK(on_wheel), v);
    gtk_widget_add_controller(w, wheel);

    GtkGesture *drag = gtk_gesture_drag_new();
    g_signal_connect(drag, "drag-begin", G_CALLBACK(on_drag_begin), v);
    g_signal_connect(drag, "drag-update", G_CALLBACK(on_drag_update), v);
    g_signal_connect(drag, "drag-end", G_CALLBACK(on_drag_end), v);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(drag));

    GtkGesture *pinch = gtk_gesture_zoom_new();
    g_signal_connect(pinch, "begin", G_CALLBACK(on_pinch_begin), v);
    g_signal_connect(pinch, "scale-changed", G_CALLBACK(on_pinch), v);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(pinch));
}

/* ---------- griglia ---------- */

#define CELL     160          /* lato della cella a zoom 1 */
#define GAP      8
#define PITCH    (CELL + GAP)
#define GRID_MAX 4.0          /* zoom massimo: celle da 640 px */
#define BIG_SIZE 640

#define IV_TYPE_GRID (iv_grid_get_type())
G_DECLARE_FINAL_TYPE(IvGrid, iv_grid, IV, GRID, GtkWidget)

struct _IvGrid {
    GtkWidget parent;
    GtkSingleSelection *sel;
    GPtrArray *bigs;          /* voci con miniatura grande (o richiesta) */
    int cols, rows;
    gboolean fit, dragging, inside;
    double zoom, px, py;      /* come IvView: px, py = spostamento dal centro */
    double mx, my;
    double drag_x, drag_y, start_x, start_y;
    double pinch_zoom;
};
G_DEFINE_TYPE(IvGrid, iv_grid, GTK_TYPE_WIDGET)

static guint sig_activated;

static void big_done(GObject *src, GAsyncResult *res, gpointer data)
{
    (void)src;
    IvItem *it = data;
    GCancellable *c = g_task_get_cancellable(G_TASK(res));
    GdkTexture *tex = g_task_propagate_pointer(G_TASK(res), NULL);
    if (tex && c == it->big_cancel && !g_cancellable_is_cancelled(c)) {
        g_set_object(&it->big, tex);
        if (grid_widget)
            gtk_widget_queue_draw(grid_widget);
    }
    g_clear_object(&tex);
    g_object_unref(it);
}

static void grid_size(IvGrid *g, double *cw, double *ch)
{
    *cw = g->cols * PITCH - GAP;
    *ch = g->rows * PITCH - GAP;
}

static double grid_fit_scale(IvGrid *g)
{
    double cw, ch;
    grid_size(g, &cw, &ch);
    return MIN(MIN(gtk_widget_get_width(GTK_WIDGET(g)) / cw,
                   gtk_widget_get_height(GTK_WIDGET(g)) / ch), 2.0);
}

static double grid_scale(IvGrid *g)
{
    return g->fit ? grid_fit_scale(g) : g->zoom;
}

/* sceglie le colonne in modo che tutte le immagini stiano nella finestra
 * con le celle più grandi possibile */
static void grid_relayout(IvGrid *g)
{
    guint n = g_list_model_get_n_items(G_LIST_MODEL(g->sel));
    double W = gtk_widget_get_width(GTK_WIDGET(g));
    double H = gtk_widget_get_height(GTK_WIDGET(g)), best = 0;
    g->cols = g->rows = 1;
    for (guint c = 1; c <= n; c++) {
        guint r = (n + c - 1) / c;
        double s = MIN(W / (c * PITCH - GAP), H / (r * PITCH - GAP));
        if (s > best) {
            best = s;
            g->cols = c;
            g->rows = r;
        }
    }
}

static void grid_clamp(IvGrid *g)
{
    double cw, ch, s = grid_scale(g);
    grid_size(g, &cw, &ch);
    double lx = MAX(0, (cw * s - gtk_widget_get_width(GTK_WIDGET(g))) / 2);
    double ly = MAX(0, (ch * s - gtk_widget_get_height(GTK_WIDGET(g))) / 2);
    g->px = CLAMP(g->px, -lx, lx);
    g->py = CLAMP(g->py, -ly, ly);
}

static void grid_changed(IvGrid *g)
{
    grid_clamp(g);
    gtk_widget_queue_draw(GTK_WIDGET(g));
}

static void grid_zoom_at(IvGrid *g, double z, double x, double y)
{
    double old = grid_scale(g), fit = grid_fit_scale(g);
    z = CLAMP(z, fit, MAX(GRID_MAX, fit));
    x -= gtk_widget_get_width(GTK_WIDGET(g)) / 2.0;
    y -= gtk_widget_get_height(GTK_WIDGET(g)) / 2.0;
    g->px = x - (x - g->px) * z / old;
    g->py = y - (y - g->py) * z / old;
    g->zoom = z;
    g->fit = z <= fit * 1.0001;
    if (g->fit)
        g->px = g->py = 0;
    grid_changed(g);
}

static void grid_zoom_by(IvGrid *g, double k)
{
    grid_zoom_at(g, grid_scale(g) * k, gtk_widget_get_width(GTK_WIDGET(g)) / 2.0,
                 gtk_widget_get_height(GTK_WIDGET(g)) / 2.0);
}

static void grid_fit(IvGrid *g)
{
    g->fit = TRUE;
    g->px = g->py = 0;
    grid_changed(g);
}

static void grid_pan(IvGrid *g, double dx, double dy)
{
    if (g->fit)
        return;   /* tutto è già visibile */
    g->px += dx;
    g->py += dy;
    grid_changed(g);
}

static void item_drop_big(IvItem *it);

static void grid_release(IvGrid *g)
{
    for (guint i = 0; i < g->bigs->len; i++)
        item_drop_big(g->bigs->pdata[i]);
    g_ptr_array_set_size(g->bigs, 0);
}

static void grid_enter(IvGrid *g)
{
    g->fit = TRUE;
    g->px = g->py = 0;
    grid_relayout(g);
    gtk_widget_queue_draw(GTK_WIDGET(g));
}

static int grid_cell_at(IvGrid *g, double x, double y)
{
    double cw, ch, s = grid_scale(g);
    grid_size(g, &cw, &ch);
    double cx = (x - (gtk_widget_get_width(GTK_WIDGET(g)) - cw * s) / 2 - g->px) / s;
    double cy = (y - (gtk_widget_get_height(GTK_WIDGET(g)) - ch * s) / 2 - g->py) / s;
    if (cx < 0 || cy < 0 || fmod(cx, PITCH) > CELL || fmod(cy, PITCH) > CELL)
        return -1;
    int c = cx / PITCH, r = cy / PITCH;
    if (c >= g->cols)
        return -1;
    guint idx = r * g->cols + c;
    return idx < g_list_model_get_n_items(G_LIST_MODEL(g->sel)) ? (int)idx : -1;
}

static void draw_outline(GtkSnapshot *snap, double x, double y, double w, double h,
                         const GdkRGBA *col, float bw)
{
    graphene_rect_t r = GRAPHENE_RECT_INIT(x, y, w, h);
    GskRoundedRect rr;
    gsk_rounded_rect_init_from_rect(&rr, &r, 0);
    float widths[4] = {bw, bw, bw, bw};
    GdkRGBA cols[4] = {*col, *col, *col, *col};
    gtk_snapshot_append_border(snap, &rr, widths, cols);
}

static void grid_snapshot(GtkWidget *widget, GtkSnapshot *snap)
{
    IvGrid *g = IV_GRID(widget);
    GListModel *model = G_LIST_MODEL(g->sel);
    int W = gtk_widget_get_width(widget), H = gtk_widget_get_height(widget);
    graphene_rect_t all = GRAPHENE_RECT_INIT(0, 0, W, H);
    static const GdkRGBA bg = {0.067, 0.067, 0.067, 1}, ph = {0.16, 0.16, 0.16, 1},
        accent = {0.32, 0.58, 0.89, 1}, white = {1, 1, 1, 1}, shade = {0, 0, 0, 0.85};
    gtk_snapshot_append_color(snap, &bg, &all);

    guint n = g_list_model_get_n_items(model);
    if (!n)
        return;

    GtkNative *native = gtk_widget_get_native(widget);
    double dev = native ? gdk_surface_get_scale(gtk_native_get_surface(native)) : 1;
    double cw, ch, s = grid_scale(g), cs = CELL * s, pitch = PITCH * s;
    grid_size(g, &cw, &ch);
    double ox = (W - cw * s) / 2 + g->px, oy = (H - ch * s) / 2 + g->py;
    int c0 = MAX(0, (int)floor(-ox / pitch)), c1 = MIN(g->cols - 1, (int)floor((W - ox) / pitch));
    int r0 = MAX(0, (int)floor(-oy / pitch)), r1 = MIN(g->rows - 1, (int)floor((H - oy) / pitch));
    gboolean want_big = cs * dev > CELL * 1.5;
    guint selected = gtk_single_selection_get_selected(g->sel);
    int hover = g->inside ? grid_cell_at(g, g->mx, g->my) : -1;

    gtk_snapshot_push_clip(snap, &all);
    for (int r = r0; r <= r1; r++) {
        for (int c = c0; c <= c1; c++) {
            guint idx = r * g->cols + c;
            if (idx >= n)
                break;
            IvItem *it = g_list_model_get_item(model, idx);
            double x = ox + c * pitch, y = oy + r * pitch;
            graphene_rect_t cell = GRAPHENE_RECT_INIT(x, y, cs, cs);

            item_request_thumb(it);
            GdkTexture *tex = it->thumb ? GDK_TEXTURE(it->thumb) : NULL;
            if (want_big) {
                if (it->big) {
                    tex = it->big;
                } else if (!it->big_req) {
                    it->big_req = TRUE;
                    it->big_cancel = g_cancellable_new();
                    g_ptr_array_add(g->bigs, g_object_ref(it));
                    decode_async(it->path, BIG_SIZE, G_PRIORITY_DEFAULT,
                                 it->big_cancel, big_done, g_object_ref(it));
                }
            }
            if (!tex)
                gtk_snapshot_append_color(snap, &ph, &cell);   /* in attesa */
            else {
                double tw = gdk_texture_get_width(tex), th = gdk_texture_get_height(tex);
                double k = MIN(cs / tw, cs / th);
                graphene_rect_t img = GRAPHENE_RECT_INIT(x + (cs - tw * k) / 2,
                                                         y + (cs - th * k) / 2, tw * k, th * k);
                gtk_snapshot_append_scaled_texture(snap, tex,
                    k * dev < 1 ? GSK_SCALING_FILTER_TRILINEAR : GSK_SCALING_FILTER_LINEAR, &img);
            }
            if (idx == selected)
                draw_outline(snap, x, y, cs, cs, &accent, 3);
            if ((int)idx == hover)
                draw_outline(snap, x, y, cs, cs, &white, 2);
            g_object_unref(it);
        }
    }

    /* le miniature grandi fuori dallo schermo (o a zoom basso) si liberano */
    guint lo = r0 * g->cols, hi = (r1 + 1) * g->cols;
    for (guint i = g->bigs->len; i-- > 0;) {
        IvItem *it = g->bigs->pdata[i];
        if (!want_big || it->idx < lo || it->idx >= hi) {
            item_drop_big(it);
            g_ptr_array_remove_index_fast(g->bigs, i);
        }
    }

    /* nome del file sotto il cursore */
    if (hover >= 0) {
        IvItem *it = g_list_model_get_item(model, hover);
        char *base = g_path_get_basename(it->path);
        char *name = g_filename_display_name(base);
        PangoLayout *lay = gtk_widget_create_pango_layout(widget, name);
        pango_layout_set_width(lay, MAX(50, W - 30) * PANGO_SCALE);
        pango_layout_set_ellipsize(lay, PANGO_ELLIPSIZE_MIDDLE);
        int tw, th;
        pango_layout_get_pixel_size(lay, &tw, &th);
        double pad = 6, bx = g->mx + 14, by = g->my + 18;
        if (bx + tw + 2 * pad > W)
            bx = W - tw - 2 * pad;
        if (by + th + 2 * pad > H)
            by = g->my - th - 2 * pad - 8;
        graphene_rect_t box = GRAPHENE_RECT_INIT(bx, by, tw + 2 * pad, th + 2 * pad);
        gtk_snapshot_append_color(snap, &shade, &box);
        gtk_snapshot_save(snap);
        gtk_snapshot_translate(snap, &GRAPHENE_POINT_INIT(bx + pad, by + pad));
        gtk_snapshot_append_layout(snap, lay, &white);
        gtk_snapshot_restore(snap);
        g_object_unref(lay);
        g_free(base);
        g_free(name);
        g_object_unref(it);
    }
    gtk_snapshot_pop(snap);
}

static void grid_size_allocate(GtkWidget *w, int width, int height, int baseline)
{
    (void)width; (void)height; (void)baseline;
    IvGrid *g = IV_GRID(w);
    if (g->fit)
        grid_relayout(g);
    grid_clamp(g);
}

static void grid_on_motion(GtkEventControllerMotion *c, double x, double y, IvGrid *g)
{
    (void)c;
    g->mx = x;
    g->my = y;
    g->inside = TRUE;
    gtk_widget_queue_draw(GTK_WIDGET(g));
}

static void grid_on_enter(GtkEventControllerMotion *c, double x, double y, IvGrid *g)
{
    grid_on_motion(c, x, y, g);
}

static void grid_on_leave(GtkEventControllerMotion *c, IvGrid *g)
{
    (void)c;
    g->inside = FALSE;
    gtk_widget_queue_draw(GTK_WIDGET(g));
}

static gboolean grid_on_wheel(GtkEventControllerScroll *c, double dx, double dy, IvGrid *g)
{
    (void)dx;
    if (gtk_event_controller_scroll_get_unit(c) == GDK_SCROLL_UNIT_SURFACE)
        dy /= 50;
    grid_zoom_at(g, grid_scale(g) * pow(ZOOM_STEP, -dy), g->mx, g->my);
    return TRUE;
}

static void grid_on_drag_begin(GtkGestureDrag *d, double x, double y, IvGrid *g)
{
    (void)d;
    g->drag_x = g->px;
    g->drag_y = g->py;
    g->start_x = x;
    g->start_y = y;
    g->dragging = FALSE;
}

static void grid_on_drag_update(GtkGestureDrag *d, double dx, double dy, IvGrid *g)
{
    (void)d;
    if (!g->dragging && hypot(dx, dy) < 5)
        return;   /* sotto soglia è un clic, non un pan */
    if (!g->dragging) {
        g->dragging = TRUE;
        if (g->fit) {
            g->zoom = grid_scale(g);
            g->fit = FALSE;
        }
        gtk_widget_set_cursor_from_name(GTK_WIDGET(g), "grabbing");
    }
    g->px = g->drag_x + dx;
    g->py = g->drag_y + dy;
    grid_changed(g);
}

static void grid_on_drag_end(GtkGestureDrag *d, double dx, double dy, IvGrid *g)
{
    (void)d; (void)dx; (void)dy;
    if (!g->dragging) {
        int idx = grid_cell_at(g, g->start_x, g->start_y);
        if (idx >= 0)
            g_signal_emit(g, sig_activated, 0, (guint)idx);
    }
    g->dragging = FALSE;
    gtk_widget_set_cursor(GTK_WIDGET(g), NULL);
}

static void grid_on_pinch_begin(GtkGesture *gs, GdkEventSequence *s, IvGrid *g)
{
    (void)gs; (void)s;
    g->pinch_zoom = grid_scale(g);
}

static void grid_on_pinch(GtkGestureZoom *gs, double scale, IvGrid *g)
{
    double x, y;
    if (gtk_gesture_get_bounding_box_center(GTK_GESTURE(gs), &x, &y))
        grid_zoom_at(g, g->pinch_zoom * scale, x, y);
}

static void grid_dispose(GObject *o)
{
    IvGrid *g = IV_GRID(o);
    if (g->bigs) {
        grid_release(g);
        g_clear_pointer(&g->bigs, g_ptr_array_unref);
    }
    g_clear_object(&g->sel);
    if (grid_widget == GTK_WIDGET(o))
        grid_widget = NULL;
    G_OBJECT_CLASS(iv_grid_parent_class)->dispose(o);
}

static void iv_grid_class_init(IvGridClass *k)
{
    G_OBJECT_CLASS(k)->dispose = grid_dispose;
    GTK_WIDGET_CLASS(k)->snapshot = grid_snapshot;
    GTK_WIDGET_CLASS(k)->size_allocate = grid_size_allocate;
    sig_activated = g_signal_new("activated", IV_TYPE_GRID, G_SIGNAL_RUN_LAST, 0,
                                 NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_UINT);
}

static void iv_grid_init(IvGrid *g)
{
    GtkWidget *w = GTK_WIDGET(g);
    g->fit = TRUE;
    g->cols = g->rows = 1;
    g->bigs = g_ptr_array_new_with_free_func(g_object_unref);
    grid_widget = w;

    GtkEventController *motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "motion", G_CALLBACK(grid_on_motion), g);
    g_signal_connect(motion, "enter", G_CALLBACK(grid_on_enter), g);
    g_signal_connect(motion, "leave", G_CALLBACK(grid_on_leave), g);
    gtk_widget_add_controller(w, motion);

    GtkEventController *wheel =
        gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    g_signal_connect(wheel, "scroll", G_CALLBACK(grid_on_wheel), g);
    gtk_widget_add_controller(w, wheel);

    GtkGesture *drag = gtk_gesture_drag_new();
    g_signal_connect(drag, "drag-begin", G_CALLBACK(grid_on_drag_begin), g);
    g_signal_connect(drag, "drag-update", G_CALLBACK(grid_on_drag_update), g);
    g_signal_connect(drag, "drag-end", G_CALLBACK(grid_on_drag_end), g);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(drag));

    GtkGesture *pinch = gtk_gesture_zoom_new();
    g_signal_connect(pinch, "begin", G_CALLBACK(grid_on_pinch_begin), g);
    g_signal_connect(pinch, "scale-changed", G_CALLBACK(grid_on_pinch), g);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(pinch));
}

static GtkWidget *grid_new(GtkSingleSelection *sel)
{
    IvGrid *g = g_object_new(IV_TYPE_GRID, NULL);
    g->sel = g_object_ref(sel);
    gtk_widget_set_hexpand(GTK_WIDGET(g), TRUE);
    gtk_widget_set_vexpand(GTK_WIDGET(g), TRUE);
    return GTK_WIDGET(g);
}

/* ---------- elenco dei file ---------- */

static gboolean is_image(const char *name)
{
    static GHashTable *exts;
    if (!exts) {
        exts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        GSList *formats = gdk_pixbuf_get_formats();
        for (GSList *f = formats; f; f = f->next) {
            char **e = gdk_pixbuf_format_get_extensions(f->data);
            for (int i = 0; e[i]; i++)
                g_hash_table_add(exts, g_ascii_strdown(e[i], -1));
            g_strfreev(e);
        }
        g_slist_free(formats);
    }
    const char *dot = strrchr(name, '.');
    if (!dot)
        return FALSE;
    char *low = g_ascii_strdown(dot + 1, -1);
    gboolean ok = g_hash_table_contains(exts, low);
    g_free(low);
    return ok;
}

static int cmp_names(gconstpointer a, gconstpointer b)
{
    char *na = g_filename_display_name(*(char *const *)a);
    char *nb = g_filename_display_name(*(char *const *)b);
    char *ka = g_utf8_collate_key_for_filename(na, -1);
    char *kb = g_utf8_collate_key_for_filename(nb, -1);
    int r = strcmp(ka, kb);   /* ordine naturale: 2 prima di 10 */
    g_free(na); g_free(nb); g_free(ka); g_free(kb);
    return r;
}

static void list_dir(const char *dir, GPtrArray *out)
{
    GDir *d = g_dir_open(dir, 0, NULL);
    if (!d)
        return;
    const char *name;
    while ((name = g_dir_read_name(d)))
        if (name[0] != '.' && is_image(name))
            g_ptr_array_add(out, g_build_filename(dir, name, NULL));
    g_dir_close(d);
    g_ptr_array_sort(out, cmp_names);
}

/* ---------- finestra ---------- */

typedef struct {
    GtkWindow *win;
    IvView *view;
    GtkWidget *strip, *list, *message, *overlay, *grid, *gridbtn;
    gboolean strip_was_visible;
    GtkSingleSelection *sel;
    GCancellable *loading;
} App;

static IvItem *current_item(App *a)
{
    return gtk_single_selection_get_selected_item(a->sel);
}

static void update_title(App *a)
{
    if (gtk_widget_get_visible(a->grid)) {
        char *t = g_strdup_printf("iview  -  %u immagini",
                                  g_list_model_get_n_items(G_LIST_MODEL(a->sel)));
        gtk_window_set_title(a->win, t);
        g_free(t);
        return;
    }
    IvItem *it = current_item(a);
    if (!it)
        return;
    char *base = g_path_get_basename(it->path);
    char *name = g_filename_display_name(base);
    char *title = g_strdup_printf("%s  [%u/%u]  %d%%", name,
        gtk_single_selection_get_selected(a->sel) + 1,
        g_list_model_get_n_items(G_LIST_MODEL(a->sel)),
        (int)lround(view_zoom(a->view) * 100));
    gtk_window_set_title(a->win, title);
    g_free(base); g_free(name); g_free(title);
}

static void image_done(GObject *src, GAsyncResult *res, gpointer data)
{
    (void)src;
    App *a = data;
    GError *err = NULL;
    GdkTexture *tex = g_task_propagate_pointer(G_TASK(res), &err);
    if (g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_error_free(err);
        return;
    }
    view_set_texture(a->view, tex);
    gtk_label_set_text(GTK_LABEL(a->message), err ? err->message : "");
    gtk_widget_set_visible(a->message, err != NULL);
    g_clear_object(&tex);
    g_clear_error(&err);
}

static gboolean scroll_to_current(gpointer data)
{
    App *a = data;
    guint i = gtk_single_selection_get_selected(a->sel);
    if (i != GTK_INVALID_LIST_POSITION)
        gtk_list_view_scroll_to(GTK_LIST_VIEW(a->list), i, GTK_LIST_SCROLL_NONE, NULL);
    return G_SOURCE_REMOVE;
}

static void on_selected(App *a)
{
    IvItem *it = current_item(a);
    if (!it)
        return;
    if (a->loading) {
        g_cancellable_cancel(a->loading);
        g_object_unref(a->loading);
    }
    a->loading = g_cancellable_new();
    decode_async(it->path, 0, G_PRIORITY_HIGH, a->loading, image_done, a);
    update_title(a);
    g_idle_add(scroll_to_current, a);
}

static void step(App *a, int delta)
{
    int n = g_list_model_get_n_items(G_LIST_MODEL(a->sel));
    if (n < 2)
        return;
    int i = gtk_single_selection_get_selected(a->sel);
    gtk_single_selection_set_selected(a->sel, ((i + delta) % n + n) % n);
}

static void toggle_fullscreen(App *a)
{
    if (gtk_window_is_fullscreen(a->win))
        gtk_window_unfullscreen(a->win);
    else
        gtk_window_fullscreen(a->win);
}

static void set_grid(App *a, gboolean on)
{
    if (on == gtk_widget_get_visible(a->grid))
        return;
    if (on) {
        if (!g_list_model_get_n_items(G_LIST_MODEL(a->sel)))
            return;
        a->strip_was_visible = gtk_widget_get_visible(a->strip);
        gtk_widget_set_visible(a->strip, FALSE);
        grid_enter(IV_GRID(a->grid));
        gtk_widget_set_visible(a->grid, TRUE);
    } else {
        grid_release(IV_GRID(a->grid));
        gtk_widget_set_visible(a->grid, FALSE);
        gtk_widget_set_visible(a->strip, a->strip_was_visible);
        g_idle_add(scroll_to_current, a);
    }
    update_title(a);
}

static void on_grid_button(GtkButton *b, App *a)
{
    (void)b;
    set_grid(a, !gtk_widget_get_visible(a->grid));
}

static void on_grid_activated(IvGrid *g, guint idx, App *a)
{
    (void)g;
    gtk_single_selection_set_selected(a->sel, idx);
    set_grid(a, FALSE);
}

/* i 9 pallini, disegnati a mano per non dipendere dal tema delle icone */
static void dots_draw(GtkDrawingArea *da, cairo_t *cr, int w, int h, gpointer d)
{
    (void)da; (void)d;
    cairo_set_source_rgba(cr, 1, 1, 1, 0.92);
    for (int i = -1; i <= 1; i++) {
        for (int j = -1; j <= 1; j++) {
            cairo_new_sub_path(cr);
            cairo_arc(cr, w / 2.0 + i * 7, h / 2.0 + j * 7, 2.2, 0, 2 * G_PI);
        }
    }
    cairo_fill(cr);
}

/* il pulsante compare solo avvicinando il mouse all'angolo in alto a destra */
static void on_overlay_motion(GtkEventControllerMotion *c, double x, double y, App *a)
{
    (void)c;
    int w = gtk_widget_get_width(a->overlay);
    if (x > w - 140 && y < 90)
        gtk_widget_add_css_class(a->gridbtn, "show");
    else
        gtk_widget_remove_css_class(a->gridbtn, "show");
}

static void on_overlay_leave(GtkEventControllerMotion *c, App *a)
{
    (void)c;
    gtk_widget_remove_css_class(a->gridbtn, "show");
}

static gboolean on_key(GtkEventControllerKey *c, guint key, guint code,
                       GdkModifierType mods, App *a)
{
    (void)c; (void)code;
    if (mods & (GDK_CONTROL_MASK | GDK_ALT_MASK))
        return FALSE;

    guint n = g_list_model_get_n_items(G_LIST_MODEL(a->sel));

    if (gtk_widget_get_visible(a->grid)) {
        IvGrid *g = IV_GRID(a->grid);
        switch (key) {
        case GDK_KEY_plus: case GDK_KEY_equal: case GDK_KEY_KP_Add:
            grid_zoom_by(g, ZOOM_STEP); break;
        case GDK_KEY_minus: case GDK_KEY_KP_Subtract:
            grid_zoom_by(g, 1 / ZOOM_STEP); break;
        case GDK_KEY_0:
            grid_fit(g); break;
        case GDK_KEY_Left: case GDK_KEY_h:  grid_pan(g, PAN_STEP, 0); break;
        case GDK_KEY_Right: case GDK_KEY_l: grid_pan(g, -PAN_STEP, 0); break;
        case GDK_KEY_Up: case GDK_KEY_k:    grid_pan(g, 0, PAN_STEP); break;
        case GDK_KEY_Down: case GDK_KEY_j:  grid_pan(g, 0, -PAN_STEP); break;
        case GDK_KEY_g: case GDK_KEY_Escape: case GDK_KEY_Return: case GDK_KEY_KP_Enter:
            set_grid(a, FALSE); break;
        case GDK_KEY_f: case GDK_KEY_F11:
            toggle_fullscreen(a); break;
        case GDK_KEY_q:
            gtk_window_close(a->win); break;
        default: break;
        }
        return TRUE;
    }

    switch (key) {
    case GDK_KEY_g:
        set_grid(a, TRUE); break;
    case GDK_KEY_Right: case GDK_KEY_space: case GDK_KEY_n:
        step(a, 1); break;
    case GDK_KEY_Left: case GDK_KEY_BackSpace: case GDK_KEY_p:
        step(a, -1); break;
    case GDK_KEY_Home:
        if (n) gtk_single_selection_set_selected(a->sel, 0);
        break;
    case GDK_KEY_End:
        if (n) gtk_single_selection_set_selected(a->sel, n - 1);
        break;
    case GDK_KEY_plus: case GDK_KEY_equal: case GDK_KEY_KP_Add:
        view_zoom_center(a->view, view_zoom(a->view) * ZOOM_STEP); break;
    case GDK_KEY_minus: case GDK_KEY_KP_Subtract:
        view_zoom_center(a->view, view_zoom(a->view) / ZOOM_STEP); break;
    case GDK_KEY_0:
        view_fit(a->view); break;
    case GDK_KEY_1:
        view_zoom_center(a->view, 1); break;
    case GDK_KEY_h: view_pan(a->view, PAN_STEP, 0); break;
    case GDK_KEY_l: view_pan(a->view, -PAN_STEP, 0); break;
    case GDK_KEY_k: case GDK_KEY_Up:   view_pan(a->view, 0, PAN_STEP); break;
    case GDK_KEY_j: case GDK_KEY_Down: view_pan(a->view, 0, -PAN_STEP); break;
    case GDK_KEY_t:
        gtk_widget_set_visible(a->strip, !gtk_widget_get_visible(a->strip));
        break;
    case GDK_KEY_f: case GDK_KEY_F11:
        toggle_fullscreen(a); break;
    case GDK_KEY_q: case GDK_KEY_Escape:
        gtk_window_close(a->win); break;
    default:
        return FALSE;
    }
    return TRUE;
}

/* ---------- barra delle miniature ---------- */

static void thumb_setup(GtkSignalListItemFactory *f, GtkListItem *li)
{
    (void)f;
    GtkWidget *pic = gtk_picture_new();
    gtk_picture_set_content_fit(GTK_PICTURE(pic), GTK_CONTENT_FIT_SCALE_DOWN);
    gtk_picture_set_can_shrink(GTK_PICTURE(pic), TRUE);
    gtk_widget_set_size_request(pic, THUMB_SIZE, THUMB_SIZE);
    gtk_list_item_set_child(li, pic);
}

static void thumb_bind(GtkSignalListItemFactory *f, GtkListItem *li)
{
    (void)f;
    IvItem *it = gtk_list_item_get_item(li);
    GtkWidget *pic = gtk_list_item_get_child(li);
    GBinding *b = g_object_bind_property(it, "thumb", pic, "paintable",
                                         G_BINDING_SYNC_CREATE);
    g_object_set_data(G_OBJECT(li), "binding", b);

    char *base = g_path_get_basename(it->path);
    char *name = g_filename_display_name(base);
    gtk_widget_set_tooltip_text(pic, name);
    g_free(base);
    g_free(name);

    item_request_thumb(it);
}

static void thumb_unbind(GtkSignalListItemFactory *f, GtkListItem *li)
{
    (void)f;
    g_binding_unbind(g_object_get_data(G_OBJECT(li), "binding"));
}

/* la rotella verticale scorre la barra in orizzontale */
static gboolean on_strip_wheel(GtkEventControllerScroll *c, double dx, double dy,
                               GtkScrolledWindow *sw)
{
    GtkAdjustment *adj = gtk_scrolled_window_get_hadjustment(sw);
    double k = gtk_event_controller_scroll_get_unit(c) == GDK_SCROLL_UNIT_SURFACE
             ? 1 : THUMB_SIZE;
    gtk_adjustment_set_value(adj, gtk_adjustment_get_value(adj) + (dx + dy) * k);
    return TRUE;
}

/* ---------- avvio ---------- */

static void load_css(void)
{
    GtkCssProvider *css = gtk_css_provider_new();
    gtk_css_provider_load_from_string(css,
        "window, .strip, .strip listview { background: #111; color: #ccc; }"
        ".strip listview > row { padding: 3px; border: 2px solid transparent; }"
        ".strip listview > row:selected { background: #333; border-color: #5294e2; }"
        ".gridbtn { opacity: 0; transition: opacity 150ms; background: rgba(0,0,0,.6);"
        "  background-image: none; border: none; box-shadow: none; border-radius: 8px;"
        "  min-width: 0; min-height: 0; padding: 6px; }"
        ".gridbtn.show { opacity: 1; }"
        ".gridbtn:hover { background: rgba(82,148,226,.85); }");
    gtk_style_context_add_provider_for_display(gdk_display_get_default(),
        GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);
}

static void open_window(GtkApplication *gapp, GPtrArray *paths, const char *start)
{
    App *a = g_new0(App, 1);
    load_css();

    GListStore *store = g_list_store_new(IV_TYPE_ITEM);
    guint selected = 0;
    for (guint i = 0; i < paths->len; i++) {
        IvItem *it = g_object_new(IV_TYPE_ITEM, NULL);
        it->path = g_strdup(paths->pdata[i]);
        it->idx = i;
        if (g_strcmp0(it->path, start) == 0)
            selected = i;
        g_list_store_append(store, it);
        g_object_unref(it);
    }
    a->sel = gtk_single_selection_new(G_LIST_MODEL(store));
    gtk_single_selection_set_selected(a->sel, selected);

    a->win = GTK_WINDOW(gtk_application_window_new(gapp));
    gtk_window_set_title(a->win, "iview");
    gtk_window_set_default_size(a->win, 1000, 700);
    g_object_set_data_full(G_OBJECT(a->win), "app", a, g_free);

    a->view = g_object_new(IV_TYPE_VIEW, NULL);
    gtk_widget_set_hexpand(GTK_WIDGET(a->view), TRUE);
    gtk_widget_set_vexpand(GTK_WIDGET(a->view), TRUE);

    a->message = gtk_label_new("Nessuna immagine");
    gtk_label_set_wrap(GTK_LABEL(a->message), TRUE);
    gtk_widget_set_can_target(a->message, FALSE);
    gtk_widget_set_visible(a->message, paths->len == 0);

    GtkWidget *overlay = a->overlay = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(overlay), GTK_WIDGET(a->view));

    a->grid = grid_new(a->sel);
    gtk_widget_set_visible(a->grid, FALSE);
    g_signal_connect(a->grid, "activated", G_CALLBACK(on_grid_activated), a);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), a->grid);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), a->message);

    a->gridbtn = gtk_button_new();
    GtkWidget *dots = gtk_drawing_area_new();
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(dots), 22);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(dots), 22);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(dots), dots_draw, NULL, NULL);
    gtk_button_set_child(GTK_BUTTON(a->gridbtn), dots);
    gtk_widget_add_css_class(a->gridbtn, "gridbtn");
    gtk_widget_set_halign(a->gridbtn, GTK_ALIGN_END);
    gtk_widget_set_valign(a->gridbtn, GTK_ALIGN_START);
    gtk_widget_set_margin_top(a->gridbtn, 12);
    gtk_widget_set_margin_end(a->gridbtn, 12);
    gtk_widget_set_focusable(a->gridbtn, FALSE);
    gtk_widget_set_focus_on_click(a->gridbtn, FALSE);
    gtk_widget_set_tooltip_text(a->gridbtn, "Griglia (g)");
    gtk_widget_set_visible(a->gridbtn, paths->len > 0);
    g_signal_connect(a->gridbtn, "clicked", G_CALLBACK(on_grid_button), a);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), a->gridbtn);

    GtkEventController *hover = gtk_event_controller_motion_new();
    g_signal_connect(hover, "motion", G_CALLBACK(on_overlay_motion), a);
    g_signal_connect(hover, "leave", G_CALLBACK(on_overlay_leave), a);
    gtk_widget_add_controller(overlay, hover);

    GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
    g_signal_connect(factory, "setup", G_CALLBACK(thumb_setup), NULL);
    g_signal_connect(factory, "bind", G_CALLBACK(thumb_bind), NULL);
    g_signal_connect(factory, "unbind", G_CALLBACK(thumb_unbind), NULL);

    a->list = gtk_list_view_new(GTK_SELECTION_MODEL(g_object_ref(a->sel)), factory);
    gtk_orientable_set_orientation(GTK_ORIENTABLE(a->list), GTK_ORIENTATION_HORIZONTAL);

    a->strip = gtk_scrolled_window_new();
    gtk_widget_add_css_class(a->strip, "strip");
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(a->strip),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(a->strip), a->list);

    GtkEventController *wheel =
        gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
    gtk_event_controller_set_propagation_phase(wheel, GTK_PHASE_CAPTURE);
    g_signal_connect(wheel, "scroll", G_CALLBACK(on_strip_wheel), a->strip);
    gtk_widget_add_controller(a->strip, wheel);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(box), overlay);
    gtk_box_append(GTK_BOX(box), a->strip);
    gtk_window_set_child(a->win, box);

    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key), a);
    gtk_widget_add_controller(GTK_WIDGET(a->win), keys);

    g_signal_connect_swapped(a->view, "zoomed", G_CALLBACK(update_title), a);
    g_signal_connect_swapped(a->sel, "notify::selected", G_CALLBACK(on_selected), a);

    gtk_window_present(a->win);
    on_selected(a);
}

/* un solo file: tutta la sua cartella; una cartella: il suo contenuto;
 * più file: solo quelli indicati */
static void on_open(GApplication *gapp, GFile **files, int n, const char *hint)
{
    (void)hint;
    GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
    char *start = NULL;

    if (n == 1) {
        char *path = g_file_get_path(files[0]);
        if (path && g_file_test(path, G_FILE_TEST_IS_DIR)) {
            list_dir(path, paths);
        } else if (path) {
            char *dir = g_path_get_dirname(path);
            list_dir(dir, paths);
            g_free(dir);
            if (!g_ptr_array_find_with_equal_func(paths, path, g_str_equal, NULL)) {
                g_ptr_array_add(paths, g_strdup(path));
                g_ptr_array_sort(paths, cmp_names);
            }
            start = g_strdup(path);
        }
        g_free(path);
    } else {
        for (int i = 0; i < n; i++) {
            char *path = g_file_get_path(files[i]);
            if (path)
                g_ptr_array_add(paths, path);
        }
    }

    open_window(GTK_APPLICATION(gapp), paths, start);
    g_ptr_array_unref(paths);
    g_free(start);
}

static void on_activate(GApplication *gapp)
{
    GFile *cwd = g_file_new_for_path(".");
    on_open(gapp, &cwd, 1, "");
    g_object_unref(cwd);
}

int main(int argc, char **argv)
{
    gtk_window_set_default_icon_name("iview");
    GtkApplication *app = gtk_application_new("local.iview",
        G_APPLICATION_HANDLES_OPEN | G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);
    g_signal_connect(app, "open", G_CALLBACK(on_open), NULL);
    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return status;
}
