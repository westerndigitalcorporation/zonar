// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * SPDX-FileCopyrightText: 2026 Western Digital Corporation or its affiliates.
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <math.h>
#include <glib.h>
#include <gdk/gdk.h>
#include <gtk/gtk.h>
#include <adwaita.h>

#include "znr.h"

struct znr_gui_click_info {
	struct znr_gui_blockgroup *gui_bg;
	unsigned int bg_no;

	char *extents_info;
	struct znr_extent *extents;
	unsigned int nr_extents;
};

struct znr_gui_search_info {
	/* Name of the file being searched. */
	char			*name;

	/*
	 * Set once the extents are found, must be freed by the done callback.
	 */
	char			*extents_info;

	struct znr_extent	*extents;
	unsigned int		nr_extents;

	struct znr_fs_file	*file;
};

struct znr_gui_bg_report_info {
	unsigned int starting_bg;
	unsigned int nr_bgs;

	/* Keep any tabs already open when reporting blockgroups. */
	bool	     keep_tabs;
};

/*
 * GUI blockgroups, contains the required data for rendering a blockgroups
 * and supporting per blockgroup extent tabs.
 */
struct znr_gui_blockgroup {
	unsigned int		bg_no;
	struct znr_blockgroup	*bg;
	GtkWidget		*da;
	bool			hovered;

	struct znr_gui_extents_tab *tab;
};

/*
 * Extents dialog tab data.
 */
struct znr_gui_extents_tab {
	AdwTabPage		*page;

	struct znr_fs_file	*file;
	struct znr_gui_blockgroup *bg;

	struct znr_extent	*extents;
	unsigned int		nr_extents;
};

/* Convert macros to string for CSS properties */
#define STRINGIFY(x)    #x
#define TOSTRING(x)     STRINGIFY(x)

/* CSS constants */
#define ZNR_GUI_BLOCKGROUP_MARGIN     2
#define ZNR_GUI_BLOCKGROUP_MARGINS    (ZNR_GUI_BLOCKGROUP_MARGIN * 2)

static const char *znr_gui_css_data =
	/* Scrollbar styling */
	"scrollbar.vertical slider {"
	"   min-width: 10px;"
	"}"
	/* Frame border styling (Device Info/Search Box) */
	"frame {"
	"   border: 2px solid #727272ff;"
	"   border-radius: 5px;"
	"}"
	/* Blockgroup grid background color */
	"flowbox {"
	"   background-color: #8a8484ff;"
	"}"
	"gridview {"
	"   background-color: #8a8484ff;"
	"}"
	"gridview > child {"
	"   padding: 0px;"
	"   margin: " TOSTRING(ZNR_GUI_BLOCKGROUP_MARGIN) "px;"
	"}"
	/* Watch toggle button active state */
	"button.watch:checked {"
	"   background-color: #468ee6ff;"
	"   color: white;"
	"}";

/* GUI constants */
#define ZNR_GUI_MAX_ZOOM_OUT		10
#define	ZNR_GUI_WATCH_MIN_MS		25

/*
 * GUI data.
 */
struct znr_gui {
	/*
	 * For handling signals.
	 */
	int			abort;
	GIOChannel		*gio_channel;
	int			sig_pipe[2];

	/*
	 * GUI stuff.
	 */
	GdkRGBA			color_conv;
	GdkRGBA			color_seq;
	GdkRGBA			color_seqw;
	GdkRGBA			color_meta;
	GdkRGBA			color_metaw;
	GdkRGBA			color_delta;
	GdkRGBA			color_text;
	GdkRGBA			color_jz;
	GdkRGBA			color_extent;
	GtkWidget		*window;
	GtkWidget		*legend_frame;
	GtkWidget		*show_bg_entry;
	GtkWidget		*watch_ms_entry;
	GtkWidget		*bg_status;
	GtkWidget		*search_entry;
	GtkWidget		*search_file;
	GtkWidget		*grid_view;
	GtkWidget		*watch_toggle;
	GListStore		*bg_list;

	/*
	 * Set to true if a user request for a file search is pending. If set,
	 * we do not allow the user to queue another file search.
	 */
	gboolean		refresh_pending;

	/*
	 * Set true if a user request for file search is pending. If set,
	 * we don't allow the user to queue another.
	 */
	gboolean		search_pending;

	/*
	 * Set true if a user request for blockgroup click is pending. If set,
	 * we don't allow the user to queue another.
	 */
	gboolean		click_pending;

	/*
	 * The minimum time to wait after a watch task completes, before
	 * starting the next one. This does NOT guarantee that the next one
	 * executes exactly after watch_ms. Zero if watch is disabled.
	 */
	unsigned int		watch_ms;

	/*
	 * The ID of the event source of delayed execution for a watch task.
	 * If non-zero, this means a task is queued up.
	 */
	guint			watch_source;

	/*
	 * There's a watch task ongoing. This is checked before queueing more
	 */
	gboolean		watch_pending;

	/*
	 * Tracks visible blockgroup drawing areas for updates
	 */
	GHashTable		*drawing_areas;
	unsigned long long	visible_bgs_no;

	/*
	 * Blockgroup grid control.
	 */
	unsigned int		zoom_level;
	unsigned int		nr_col;
	unsigned int		nr_col_min;
	GtkWidget		*scroll_window;
	/* Track if we are jumping to a blockgroup, so we can highlight it */
	unsigned int		show_bg;

	/* Blockgroup extents window management*/
	GtkWidget		*extents_dialog;
	AdwTabView		*extents_tab_view;

};

static struct znr_gui znrg;
static GMutex znrg_io_lock;

#define ZNR_TYPE_BLOCKGROUP_ITEM	znr_gui_bg_item_get_type()
G_DECLARE_FINAL_TYPE(znr_gui_bg_item, znr_gui_bg_item,
		     ZNR, BLOCKGROUP_ITEM, GObject)

struct _znr_gui_bg_item {
	GObject parent;
	unsigned int bg_no;
	struct znr_blockgroup *bg;
};

G_DEFINE_TYPE(znr_gui_bg_item, znr_gui_bg_item, G_TYPE_OBJECT)

static GtkWidget *znr_gui_create_grid(void);

static gboolean znr_gui_setup_refresh_task(gpointer data);

static ssize_t znr_gui_bsearch_ext(struct znr_extent *extents,
				   unsigned int nr_extents,
				   unsigned long long key,
				   unsigned long long limit);

static void znr_gui_bg_item_init(struct _znr_gui_bg_item *item)
{
	item->bg_no = 0;
	item->bg = NULL;
}

/*
 * Note: znr_gui_bg_itemClass is generated by the macro above, hence
 * we can't avoid the camelcase.
 */
static void znr_gui_bg_item_class_init(znr_gui_bg_itemClass *class) {}

static struct _znr_gui_bg_item *znr_gui_bg_item_new(unsigned int bg_no,
						    struct znr_blockgroup *bg)
{
	struct _znr_gui_bg_item *item =
		g_object_new(ZNR_TYPE_BLOCKGROUP_ITEM, NULL);

	item->bg_no = bg_no;
	item->bg = bg;

	return item;
}

static void znr_gui_update(void);

static void znr_gui_err(const char *msg, const char *fmt, ...)
{
	AdwAlertDialog *dialog;
	va_list args;
	char secondary[256];

	dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(msg, NULL));
	adw_alert_dialog_set_heading_use_markup(dialog, TRUE);
	adw_alert_dialog_set_body_use_markup(dialog, FALSE);

	if (fmt) {
		va_start(args, fmt);
		vsnprintf(secondary, sizeof(secondary), fmt, args);
		va_end(args);

		adw_alert_dialog_set_body(dialog, secondary);
	}

	adw_dialog_set_content_width(ADW_DIALOG(dialog), 450);
	gtk_widget_set_size_request(GTK_WIDGET(dialog), 450, -1);
	adw_alert_dialog_add_response(dialog, "close", "Close");
	adw_alert_dialog_set_response_appearance(dialog, "close",
						 ADW_RESPONSE_SUGGESTED);
	adw_alert_dialog_set_default_response(dialog, "close");
	adw_dialog_present(ADW_DIALOG(dialog), znrg.window);
}

static struct znr_gui_extents_tab *znr_gui_get_current_extents_tab(void)
{
	AdwTabPage *page;

	if (!znrg.extents_tab_view)
		return NULL;

	page = adw_tab_view_get_selected_page(ADW_TAB_VIEW(znrg.extents_tab_view));

	return g_object_get_data(G_OBJECT(page), "tab");
}

/*
 * Build extent information string for a file or a specific blockgroup.
 * Returns allocated string that must be freed by the caller, or NULL on error
 */
static char *znr_gui_extent_info(struct znr_extent *extents,
				 unsigned int nr_extents,
				 struct znr_fs_file *file)
{
	char *buf = NULL;
	size_t buf_size;
	size_t buf_offset = 0;
	unsigned int i;
	size_t len;

	/*
	 * Allocate buffer for extent information:
	 * - Header: ~300 bytes (file path + extent count)
	 * - Per extent: ~256 characters
	 * - Safety margin: one extent.
	 */
	buf_size = 400 + (nr_extents + 1) * ZNR_FS_EXT_INFO_SIZE;
	buf = calloc(1, buf_size);
	if (!buf) {
		znr_err("Failed to allocate memory for extent info\n");
		return NULL;
	}

	if (file)
		buf_offset = snprintf(buf, buf_size,
				      "<tt>"
				      "<b>File</b>:          %s\n"
				      "<b>Inode</b>:         %llu\n"
				      "</tt>",
				      file->path,
				      file->ino);

	if (!nr_extents) {
		buf_offset +=
			snprintf(buf + buf_offset, buf_size - buf_offset,
				 "\n<tt><i>No extents in this %s</i></tt>",
				 file ? "file" : "blockgroup");
		return buf;
	}

	buf_offset += snprintf(buf + buf_offset, buf_size - buf_offset,
			       "<tt><b>Total Extents</b>: %u</tt>\n\n",
			       nr_extents);

	for (i = 0; i < nr_extents; i++) {
		len = strlen(extents[i].info);
		if (len > buf_size - buf_offset) {
			znr_err("Extent information buffer overflow\n");
			goto out_err;
		}

		strncpy(buf + buf_offset, extents[i].info,
			buf_size - buf_offset);
		buf_offset += len;
	}

	return buf;

out_err:
	free(buf);
	return NULL;
}

static int znr_gui_report_bgs(unsigned int bg_start, unsigned int nr_bgs)
{
	int ret;

	if (bg_start >= znr.nr_bgs)
		return 0;

	if (bg_start + nr_bgs > znr.nr_bgs)
		nr_bgs = znr.nr_bgs - bg_start;

	g_mutex_lock(&znrg_io_lock);
	/* Get blockgroup information */
	ret = znr_bg_refresh(&znr.dev, znr.blk_zones, znr.nr_zones,
			     znr.bgs, bg_start, nr_bgs);
	g_mutex_unlock(&znrg_io_lock);
	if (ret < 0) {
		znr_err("Get blockgroup information failed %d (%s)\n",
			errno, strerror(errno));
		return ret;
	}

	if ((unsigned int)ret != nr_bgs) {
		znr_err("Got %d blockgroups, expected %u blockgroups\n",
			ret, nr_bgs);
		return -EIO;
	}

	return 0;
}

static void znr_gui_update(void)
{
	GHashTableIter iter;
	gpointer key, value;

	if (!znrg.drawing_areas)
		return;

	/*
	 * The drawing_areas hash table tracks all currently-bound drawing areas
	 * (blockgroups visible in the grid). znr_gui_update() is typically
	 * invoked when there are changes (e.g., extents change). So let's queue
	 * a redraw on all drawing areas to refresh blockgroup display.
	 */
	g_hash_table_iter_init(&iter, znrg.drawing_areas);
	while (g_hash_table_iter_next(&iter, &key, &value))
		gtk_widget_queue_draw(GTK_WIDGET(value));
}

static inline void znr_gui_draw_rect(cairo_t *cr, const GdkRGBA *color, double x,
				     double y, double width, double height)
{
	gdk_cairo_set_source_rgba(cr, color);
	cairo_rectangle(cr, x, y, width, height);
	cairo_fill(cr);
}

static inline long long znr_gui_draw_wp_rect(cairo_t *cr, const GdkRGBA *color,
					     double x, double y,
					     long long width, long long height,
					     unsigned long write_pointer,
					     unsigned long max_nr_sectors)
{
	long long w = width * write_pointer / max_nr_sectors;

	if (w > width)
		w = width;

	znr_gui_draw_rect(cr, color, x, 0, w, height);
	return w;
}

static void znr_gui_draw_bg_written(struct znr_blockgroup *bg,
				    cairo_t *cr, int width, int height,
				    const GdkRGBA *written)
{
	long long x;
	bool bg_full;
	unsigned long long wp, wp_delta;

	if (!znr_bg_has_wp(bg))
		return;

	if (bg->flags & ZNR_BG_HAS_DEV_ZONE_WP) {
		wp = bg->dev_zone_wp;
		bg_full = znr_bg_dev_zone_full(bg);
	} else {
		wp = bg->fs_wp;
		bg_full = znr_bg_full(bg);
	}

	if (!wp)
		return;

	/* if the blockgroup is full, draw across the full width. */
	if (bg_full) {
		gdk_cairo_set_source_rgba(cr, written);
		cairo_rectangle(cr, 0, 0, width, height);
		cairo_fill(cr);
		return;
	}

	/* Written space in blockgroup */
	x = znr_gui_draw_wp_rect(cr, written, 0, 0, width, height, wp,
				 bg->nr_sectors);

	/* To draw the delta, make sure both write pointers are valid. */
	if (!(bg->flags & ZNR_BG_HAS_FS_WP &&
	      bg->flags & ZNR_BG_HAS_DEV_ZONE_WP))
		return;

	wp_delta = bg->fs_wp - bg->dev_zone_wp;
	if (!wp_delta)
		return;

	znr_gui_draw_wp_rect(cr, &znrg.color_delta, x, 0, width, height,
			     wp_delta, bg->nr_sectors);
}

static void znr_gui_draw_bg_num(struct znr_gui_blockgroup *bg,
				cairo_t *cr, int width, int height)
{
	cairo_text_extents_t te;
	int font_size = znrg.zoom_level;
	char str[16];

	/* Draw blockgroup number */
	gdk_cairo_set_source_rgba(cr, &znrg.color_text);
	cairo_select_font_face(cr, "Monospace",
			       CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, font_size);

	snprintf(str, sizeof(str), "%u", bg->bg_no);
	cairo_text_extents(cr, str, &te);
	cairo_move_to(cr,
		      width / 2 - te.width / 2 - te.x_bearing,
		      height / 2 - te.height / 2 - te.y_bearing);
	cairo_show_text(cr, str);
}

static bool znr_gui_bg_tab_open(struct znr_gui_blockgroup *bg,
				struct znr_gui_extents_tab **ext_tab)

{
	AdwTabPage *page;
	struct znr_gui_extents_tab *tab;
	struct znr_gui_extents_tab *in_focus = znr_gui_get_current_extents_tab();
	int nr_pages, i;

	if (!in_focus->bg)
		return false;

	nr_pages = adw_tab_view_get_n_pages(znrg.extents_tab_view);
	for (i = 0; i < nr_pages; ++i) {
		page = adw_tab_view_get_nth_page(znrg.extents_tab_view, i);
		if (!page)
			continue;

		tab = g_object_get_data(G_OBJECT(page), "tab");
		if (!tab || !tab->bg)
			continue;

		if (bg == tab->bg) {
			*ext_tab = tab;
			return true;
		}
	}

	*ext_tab = NULL;
	return false;
}

static bool znr_gui_should_draw_bg_extents(struct znr_gui_blockgroup *bg,
					   struct znr_gui_extents_tab **ext_tab)
{
	struct znr_gui_extents_tab *tab = znr_gui_get_current_extents_tab();

	if (!tab)
		return false;

	if (!bg || !bg->bg)
		return false;

	if (!znrg.extents_tab_view)
		return false;

	/*
	 * If a blockgroup tab is in focus, allow drawing extents for all
	 * blockgroup tabs
	 */
	if (znr_gui_bg_tab_open(bg, ext_tab))
		return true;

	/* If a file tab is in focus, draw extents for that file */
	if (tab->file) {
		*ext_tab = tab;
		return true;
	}

	return false;
}

static void
znr_gui_draw_bg_extents(struct znr_gui_blockgroup *gui_bg, cairo_t *cr,
			int width, int height)
{
	unsigned long long bg_sect, bg_len;
	struct znr_gui_extents_tab *tab = NULL;
	struct znr_blockgroup *bg = gui_bg->bg;
	double x, y, w, h, ext_x, ext_w;
	cairo_text_extents_t te;
	struct znr_extent *ext;
	ssize_t first_ext;
	unsigned int i;
	char str[16];

	if (!znr_gui_should_draw_bg_extents(gui_bg, &tab))
		return;

	bg_sect = bg->sector;
	bg_len = bg->nr_sectors;

	/* Set up drawing style and line width for the extents highlight. */
	gdk_cairo_set_source_rgba(cr, &znrg.color_extent);
	cairo_set_font_size(cr, 10);
	cairo_set_line_width(cr, 3);
	cairo_select_font_face(cr, "Monospace",
			       CAIRO_FONT_SLANT_NORMAL,
			       CAIRO_FONT_WEIGHT_BOLD);

	/* Set drawing area with small margin */
	x = 1;
	y = 1;
	w = width - 2;
	h = height - 2;

	first_ext =  znr_gui_bsearch_ext(tab->extents, tab->nr_extents,
					 bg_sect, bg_sect + bg_len);
	if (first_ext < 0)
		return;

	g_assert(first_ext < tab->nr_extents);
	for (i = first_ext; i < tab->nr_extents; i++) {
		ext = &tab->extents[i];

		/*
		 * We've moved past the last extent that could have belonged
		 * to this blockgroup
		 */
		if (ext->sector >= bg_sect + bg_len)
			break;

		if (!znr_fs_ext_in_bg(ext, bg))
			continue;

		/*
		 * Calculate the extent rectangle position and width as a
		 * percentage of the blockgroup.
		 */
		ext_x = ((ext->sector - bg_sect) * w) / bg_len;
		ext_w = (ext->nr_sectors * w) / bg_len;

		/* Draw extent rectangle (no colour fill) */
		cairo_rectangle(cr, x + ext_x, y, ext_w, h);

		/*
		 * With heavily fragmented files, only draw the extent number
		 * if it fits in the extent
		 */
		if (ext_w <= 10.0)
			continue;

		sprintf(str, "%d", ext->idx);
		cairo_set_font_size(cr, znrg.zoom_level);
		cairo_text_extents(cr, str, &te);

		if (te.width > ext_w / 2)
			continue;

		cairo_move_to(cr,
			x + ext_x + ext_w / 2 - te.width / 2 - te.x_bearing,
			y + h - 10);
		cairo_show_text(cr, str);
	}
	cairo_stroke(cr);
}

static void znr_gui_bg_draw_cb(GtkDrawingArea *drawing_area,
			       cairo_t *cr, int width, int height,
			       gpointer user_data)
{
	struct znr_gui_blockgroup *gui_bg = user_data;
	struct znr_blockgroup *bg = gui_bg->bg;
	const GdkRGBA *written = &znrg.color_seqw;
	const char *role = "";
	unsigned long long wp_sector;
	unsigned int percent = 100;
	bool bg_full;
	char info[256];
	char wp[32];
	char type[32];
	char usage [8];
	GdkRGBA fg_color;

	if (!bg)
		return;

        /*
         * Draw the blockgroup background. Metadata blockgroups are drawn in
         * blue, otherwise the colour reflects the backing zone type.
         */
        if (bg->flags & ZNR_BG_METADATA) {
		gdk_cairo_set_source_rgba(cr, &znrg.color_meta);
		written = &znrg.color_metaw;
	} else if (znr_bg_has_wp(bg)) {
		gdk_cairo_set_source_rgba(cr, &znrg.color_seq);
	} else {
		gdk_cairo_set_source_rgba(cr, &znrg.color_conv);
	}

	cairo_rectangle(cr, 0, 0, width, height);
	cairo_fill(cr);

	znr_gui_draw_bg_written(bg, cr, width, height, written);

	/* Draw file extents */
	znr_gui_draw_bg_extents(gui_bg, cr, width, height);

	/* Draw blockgroup number */
	znr_gui_draw_bg_num(gui_bg, cr, width, height);

	/* Draw selection highlight if blockgroup is selected */
	if (gui_bg && znrg.show_bg != UINT_MAX &&
	    gui_bg->bg_no == znrg.show_bg) {
		gdk_cairo_set_source_rgba(cr, &znrg.color_jz);
		cairo_set_line_width(cr, 4);
		cairo_rectangle(cr, 2, 2, width - 4, height - 4);
		cairo_stroke(cr);
		znrg.show_bg = UINT_MAX;
	}

	/* Draw hover highlight if blockgroup is hovered */
	if (gui_bg && gui_bg->hovered) {
		gtk_widget_get_color(gui_bg->da, &fg_color);
		gdk_cairo_set_source_rgba(cr, &fg_color);
		cairo_set_line_width(cr, 3);
		cairo_rectangle(cr, 1, 1, width - 2, height - 2);
		cairo_stroke(cr);

		/* Render Blockgroup info in hover overview */
		snprintf(wp, sizeof(wp), "N/A");
		snprintf(type, sizeof(type), "Conventional");
		snprintf(usage, sizeof(usage), "N/A");

		if (znr_bg_has_wp(bg)) {
			snprintf(type, sizeof(type), "Sequential Write Required");

			if (bg->flags & ZNR_BG_HAS_DEV_ZONE_WP) {
				wp_sector = bg->dev_zone_wp;
				bg_full = znr_bg_dev_zone_full(bg);
			} else {
				wp_sector = bg->fs_wp;
				bg_full = znr_bg_full(bg);
			}

			if (!bg_full) {
				snprintf(wp, sizeof(wp), "0x%llx", wp_sector);
				percent = wp_sector * 100 / bg->nr_sectors;
			}
			snprintf(usage, sizeof(usage), "%u%%", percent);
		}

		if (bg->flags & ZNR_BG_EMPTY)
			role = " • Unallocated";
		else if (bg->flags & ZNR_BG_METADATA)
			role = " • Metadata";

		snprintf(info, sizeof(info),
			 "Blockgroup [%u]: %s • Start: 0x%llx Size: 0x%llx sectors • WP: %s • Usage: %s%s",
			 gui_bg->bg_no, type, bg->sector, bg->nr_sectors,
			 wp, usage, role);
		gtk_editable_set_text(GTK_EDITABLE(znrg.bg_status), info);
	}
}

static void znr_gui_bg_enter_cb(GtkEventControllerMotion *self,
				double x __attribute__((unused)),
				double y __attribute__((unused)),
				gpointer user_data)
{
	struct znr_gui_blockgroup *gui_bg = user_data;

	if (!gui_bg || !self || !gui_bg->da)
		return;

	gui_bg->hovered = true;
	gtk_widget_queue_draw(gui_bg->da);
}

static void znr_gui_bg_leave_cb(GtkEventControllerMotion *self,
				gpointer user_data)
{
	struct znr_gui_blockgroup *gui_bg = user_data;

	if (!gui_bg || !self || !gui_bg->da)
		return;

	gui_bg->hovered = false;
	gtk_widget_queue_draw(gui_bg->da);
}

static void znr_gui_close_extents_tab(struct znr_gui_extents_tab *tab)
{
	if (!tab || !tab->page)
		return;

	g_object_set_data(G_OBJECT(tab->page), "tab", (gpointer)NULL);
	if (tab->bg)
		tab->bg->tab = NULL;
	else if (tab->file)
		znr_fs_free_file(tab->file);

	free(tab->extents);
	free(tab);
}

static void znr_gui_close_all_extents_tabs(void)
{
	struct znr_gui_extents_tab *tab;
	AdwTabPage *page;
	int nr_pages, i;

	if (!znrg.extents_dialog)
		return;

	nr_pages = adw_tab_view_get_n_pages(znrg.extents_tab_view);
	for (i = 0; i < nr_pages; ++i) {
		page = adw_tab_view_get_nth_page(znrg.extents_tab_view, i);
		if (!page)
			return;
		tab = g_object_get_data(G_OBJECT(page), "tab");
		znr_gui_close_extents_tab(tab);
	}
}

static void znr_gui_close_extents_dialog(void)
{
	if (!znrg.extents_dialog)
		return;

	znr_gui_close_all_extents_tabs();
	gtk_window_close(GTK_WINDOW(znrg.extents_dialog));

	znrg.extents_tab_view = NULL;
	znrg.extents_dialog = NULL;

	znr_gui_update();
}

static void
znr_gui_extents_dialog_close_cb(GtkWidget *widget __attribute__((unused)),
				gpointer user_data)
{
	znr_gui_close_extents_dialog();
}

static gboolean znr_gui_extents_tab_close_cb(AdwTabView *tab_view,
					     AdwTabPage *page,
					     gpointer user_data)
{
	struct znr_gui_extents_tab *tab;

	/* If this is the last tab, close the entire dialog */
	if (adw_tab_view_get_n_pages(tab_view) == 1) {
		znr_gui_close_extents_dialog();
		return GDK_EVENT_STOP;
	}

	tab = (struct znr_gui_extents_tab *)
		g_object_get_data(G_OBJECT(page), "tab");
	if (tab) {
		znr_gui_close_extents_tab(tab);
		znr_gui_update();
	}

	return GDK_EVENT_PROPAGATE;
}

static void znr_gui_extents_tab_focus_cb(GObject *object, GParamSpec *pspec,
					 gpointer __attribute__((unused)))
{
	struct znr_gui_extents_tab *tab = znr_gui_get_current_extents_tab();

	if (!tab)
		return;

	if (tab->bg) {
		znrg.show_bg = tab->bg->bg_no;
		gtk_grid_view_scroll_to(GTK_GRID_VIEW(znrg.grid_view),
					tab->bg->bg_no,
					GTK_LIST_SCROLL_FOCUS, NULL);
	}

	znr_gui_update();
}

static void znr_gui_open_extents_dialog(void)
{
	GtkEventController *controller;
	GtkWidget *tab_toolbar;
	AdwTabBar *tab_bar;
	GtkWidget *dialog;

	if (znrg.extents_dialog)
		return;

	/*
	 * Default libadwaita behavior is to hide tabs if N tabs == 1.
	 * Having the blockgroup number visible at all times in the tab
	 * is useful, so disable autohide.
	 */
	znrg.extents_tab_view = adw_tab_view_new();
	tab_bar = adw_tab_bar_new();
	adw_tab_bar_set_autohide(tab_bar, false);
	adw_tab_bar_set_view(tab_bar, znrg.extents_tab_view);

	tab_toolbar = adw_toolbar_view_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(tab_toolbar),
				     GTK_WIDGET(tab_bar));
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(tab_toolbar),
				     GTK_WIDGET(znrg.extents_tab_view));

	dialog = gtk_window_new();
	gtk_window_set_child(GTK_WINDOW(dialog),
			     GTK_WIDGET(tab_toolbar));
	gtk_window_set_default_size(GTK_WINDOW(dialog), 700, 500);
	gtk_window_set_title(GTK_WINDOW(dialog), "Extents Information");
	gtk_window_set_modal(GTK_WINDOW(dialog), false);
	gtk_window_set_resizable(GTK_WINDOW(dialog), true);
	gtk_window_set_destroy_with_parent(GTK_WINDOW(dialog), true);
	gtk_window_set_transient_for(GTK_WINDOW(dialog),
				     GTK_WINDOW(znrg.window));
	znrg.extents_dialog = dialog;

	controller = gtk_event_controller_focus_new();
	gtk_widget_add_controller(dialog, controller);

	g_signal_connect(dialog, "close-request",
			 G_CALLBACK(znr_gui_extents_dialog_close_cb),
			 NULL);
	g_signal_connect(znrg.extents_tab_view, "close-page",
			 G_CALLBACK(znr_gui_extents_tab_close_cb),
			 NULL);
	g_signal_connect(znrg.extents_tab_view,
			 "notify::selected-page",
			 G_CALLBACK(znr_gui_extents_tab_focus_cb), NULL);
	gtk_window_present(GTK_WINDOW(dialog));
}

static struct znr_gui_extents_tab *
znr_gui_add_extents_dialog_tab(char *tab_label,
			       GtkTextBuffer *tab_text_buffer)
{
	GtkWidget *extents_view, *extents_scroll, *extents_text;
	struct znr_gui_extents_tab *tab;

	tab = calloc(1, sizeof(*tab));
	if (!tab) {
		znr_gui_err("Failed to allocate new tab", NULL);
		return NULL;
	}

	/* Make sure we have an extents dialog window. */
	znr_gui_open_extents_dialog();

	/* Scrolled window for the tab text */
	extents_view = adw_view_stack_new();
	extents_scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(extents_scroll),
				GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
	gtk_widget_set_hexpand(extents_scroll, TRUE);
	gtk_widget_set_vexpand(extents_scroll, TRUE);

	extents_text = gtk_text_view_new();
	gtk_text_view_set_buffer(GTK_TEXT_VIEW(extents_text), tab_text_buffer);
	gtk_text_view_set_editable(GTK_TEXT_VIEW(extents_text), FALSE);
	gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(extents_text), FALSE);

	gtk_text_view_set_top_margin(GTK_TEXT_VIEW(extents_text), 10);
	gtk_text_view_set_left_margin(GTK_TEXT_VIEW(extents_text), 20);
	gtk_text_view_set_right_margin(GTK_TEXT_VIEW(extents_text), 10);
	gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(extents_text), 50);

	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(extents_scroll),
				      extents_text);

	adw_view_stack_add_titled_with_icon(ADW_VIEW_STACK(extents_view),
					    extents_scroll,
					    tab_label, tab_label,
					    "info-outline-symbolic");

	/* Add a new tab for this blockgroup */
	tab->page = adw_tab_view_append(znrg.extents_tab_view, extents_view);
	adw_tab_page_set_title(tab->page, tab_label);
	g_object_set_data(G_OBJECT(tab->page), "tab", (gpointer)tab);
	adw_tab_view_set_selected_page(znrg.extents_tab_view, tab->page);

	return tab;
}

static void znr_gui_free_click_info(gpointer data)
{
	struct znr_gui_click_info *info = data;

	free(info->extents);
	free(info->extents_info);
	g_free(info);
}

static void znr_gui_click_task(GTask *task,
			       gpointer source_object,
			       gpointer data,
			       GCancellable *cancellable)
{
	struct znr_gui_click_info *info = data;
	struct znr_blockgroup *bg;
	struct znr_extent *extents = NULL;
	unsigned int nr_extents = 0;
	char *extents_info = NULL;
	int ret;

	g_assert(info);
	g_assert(znrg.click_pending);

	ret = znr_gui_report_bgs(info->bg_no, 1);
	if (ret) {
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED,
					"Report blockgroups for blockgroup %u failed (%s)",
					info->bg_no, strerror(errno));
		goto free;
	}

	bg = &znr.bgs[info->bg_no];
	g_mutex_lock(&znrg_io_lock);
	ret = znr_fs_get_extents_in_range(bg->sector, bg->nr_sectors,
					  bg->fs_device_type, &extents,
					  &nr_extents);
	g_mutex_unlock(&znrg_io_lock);
	if (ret) {
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED,
					"Failed to get blockgroup extents");
		goto free;
	}

	extents_info = znr_gui_extent_info(extents, nr_extents, NULL);
	if (!extents_info) {
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED,
					"Failed to get extent information");
		free(extents);
		goto free;
	}

	info->extents = extents;
	info->nr_extents = nr_extents;
	info->extents_info = extents_info;

	g_task_return_pointer(task, info, znr_gui_free_click_info);
	return;

free:
	znr_gui_free_click_info(info);
}

static void znr_gui_click_done(GObject *source,
			       GAsyncResult *res,
			       gpointer user_data)
{
	GError *error = NULL;
	struct znr_gui_click_info *info =
		g_task_propagate_pointer(G_TASK(res), &error);
	struct znr_gui_blockgroup *gui_bg;
	struct znr_blockgroup *bg;
	struct znr_gui_extents_tab *tab;
	GtkTextBuffer *text_buffer;
	GtkTextIter iter;
	char wp_str[32] = "N/A";
	char nr_zones_str[32] = "N/A";
	char info_str[256];
	char tab_label[32];
	unsigned long long wp;
	bool bg_full;

	g_assert(znrg.click_pending);
	znrg.click_pending = false;

	if (error) {
		znr_gui_err("Report Blockgroup Failed", "%s", error->message);
		g_error_free(error);
		return;
	}

	gui_bg = info->gui_bg;
	bg = &znr.bgs[info->bg_no];

	/* Set the extents information text. */
	text_buffer = gtk_text_buffer_new(NULL);
	gtk_text_buffer_get_start_iter(text_buffer, &iter);

	if (znr_bg_has_wp(bg)) {
		if (bg->flags & ZNR_BG_HAS_DEV_ZONE_WP) {
			wp = bg->dev_zone_wp;
			bg_full = znr_bg_dev_zone_full(bg);
		} else {
			wp = bg->fs_wp;
			bg_full = znr_bg_full(bg);
		}

		if (bg_full)
			snprintf(wp_str, sizeof(wp_str), "N/A (Blockgroup full)");
		else
			snprintf(wp_str, sizeof(wp_str), "%llu", wp);
	}

	if (bg->nr_zones)
		snprintf(nr_zones_str, sizeof(nr_zones_str), "%llu",
			 bg->nr_zones);

	snprintf(info_str, sizeof(info_str),
		 "<b>Blockgroup %u</b>\nSector: 0x%llx\nSize: 0x%llx sectors\n"
		 "WP: %s\nNumber of backing zones: %s\n",
		 info->bg_no, bg->sector, bg->nr_sectors, wp_str,
		 nr_zones_str);

	gtk_text_buffer_insert_markup(text_buffer, &iter, info_str,
				      strlen(info_str));
	gtk_text_buffer_insert_markup(text_buffer, &iter, info->extents_info,
				      strlen(info->extents_info));

	/* Open the tab */
	snprintf(tab_label, sizeof(tab_label), "Blockgroup %u",
		 info->bg_no);
	tab = znr_gui_add_extents_dialog_tab(tab_label, text_buffer);
	if (!tab) {
		znr_gui_free_click_info(info);
		return;
	}

	if (gui_bg) {
		gui_bg->tab = tab;
		tab->bg = gui_bg;
	}
	tab->extents = info->extents;
	tab->nr_extents = info->nr_extents;

	free(info->extents_info);
	g_free(info);

	znr_gui_update();
}

static int znr_gui_setup_click_task(struct znr_gui_blockgroup *gui_bg)
{
	GTask *task;
	struct znr_gui_click_info *info;
	GAsyncReadyCallback done = znr_gui_click_done;

	g_assert(gui_bg);

	if (znrg.click_pending) {
		znr_err("Blockgroup click busy\n");
		return 1;
	}

	info = g_new0(struct znr_gui_click_info, 1);
	if (!info)
		return 1;

	info->gui_bg = gui_bg;
	info->bg_no = gui_bg->bg_no;

	znrg.click_pending = true;
	task = g_task_new(NULL, NULL, done, NULL);
	g_task_set_task_data(task, info, NULL);
	g_task_run_in_thread(task, znr_gui_click_task);
	g_object_unref(task);
	return 0;
}

static void znr_gui_click_bg_cb(GtkGestureClick *self, gint n_press,
				gdouble x, gdouble y, gpointer user_data)
{
	struct znr_gui_blockgroup *gui_bg =
		(struct znr_gui_blockgroup *)user_data;
	int ret;

	if (!gui_bg || !gui_bg->bg || znrg.watch_ms || znrg.watch_pending ||
	    znrg.watch_source || znrg.click_pending || znrg.search_pending)
		return;

	/* If the blockgroup already has a tab, focus it. */
	if (gui_bg->tab) {
		adw_tab_view_set_selected_page(znrg.extents_tab_view,
					       gui_bg->tab->page);
		return;
	}

	ret = znr_gui_setup_click_task(gui_bg);
	if (ret)
		znr_err("Failed to setup click task\n");
}

static void znr_gui_draw_legend(char *str, const GdkRGBA *color, cairo_t *cr,
				gint *x, gint y, GtkWidget *widget)
{
	cairo_text_extents_t te;
	GdkRGBA fg_color;
	gint w = 10;

	/* Get foreground color from theme */
	gtk_widget_get_color(widget, &fg_color);

	/* Draw box border with theme foreground color */
	gdk_cairo_set_source_rgba(cr, &fg_color);
	cairo_set_line_width(cr, 2);
	cairo_rectangle(cr, *x, y - w / 2, w, w);
	cairo_stroke_preserve(cr);

	/* Fill box with blockgroup color */
	gdk_cairo_set_source_rgba(cr, color);
	cairo_fill(cr);
	*x += w;

	/* Draw text with theme foreground color */
	gdk_cairo_set_source_rgba(cr, &fg_color);
	cairo_text_extents(cr, str, &te);
	cairo_move_to(cr,
		      *x + 5 - te.x_bearing,
		      y - te.height / 2 - te.y_bearing);
	cairo_show_text(cr, str);
	*x += te.x_advance + 20;
}

static void znr_gui_draw_legend_cb(GtkDrawingArea *drawing_area,
				   cairo_t *cr,
				   int width  __attribute__((unused)),
				   int height  __attribute__((unused)),
				   gpointer user_data  __attribute__((unused)))
{
	gint x = 80, y = 8;
	GtkWidget *widget = GTK_WIDGET(drawing_area);

	/* Set font. */
	cairo_select_font_face(cr, "Monospace",
			       CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, 10);

	/* Blockgroup backed by conventional zones. */
	znr_gui_draw_legend("Conventional",
			    &znrg.color_conv, cr, &x, y, widget);

	/* Blockgroup backed by sequential write zones. */
	znr_gui_draw_legend("Sequential (free)",
			    &znrg.color_seq, cr, &x, y, widget);

	/* Blockgroup sequentially written (write-pointer). */
	znr_gui_draw_legend("Sequential (Written)",
			    &znrg.color_seqw, cr, &x, y, widget);

	/*
	 * Blockgroup storing filesystem metadata. Only shown for filesystems
	 * that can store metadata on sequential zones.
	 */
	if (znr_fs_seqwr_has_metadata(&znr.mnt_dir.f))
		znr_gui_draw_legend("Metadata",
				    &znrg.color_metaw, cr, &x, y, widget);

	/* File extent highlight. */
	znr_gui_draw_legend("File Extent",
			    &znrg.color_extent, cr, &x, y, widget);

	/*
	 * Difference of the filesystem allocated and the device
	 * zone write pointer.
	 */
	znr_gui_draw_legend("Unwritten (allocated, not written)",
			    &znrg.color_delta, cr, &x, y, widget);
}

static void znr_gui_bg_da_size(int *width, int *height)
{
	/* Use a 2.5 : 1 aspect ratio for a blockgroup drawing area size */
	if (width)
		*width = znrg.zoom_level * 15;
	if (height)
		*height = znrg.zoom_level * 6;
}

/*
 * Helper to resize a single drawing area widget
 */
static void znr_gui_resize_drawing_area(gpointer key, gpointer value,
					gpointer user_data)
{
	GtkWidget *da = GTK_WIDGET(value);
	int zw, zh;

	znr_gui_bg_da_size(&zw, &zh);
	gtk_widget_set_size_request(da, zw, zh);
	gtk_widget_queue_resize(da);
}

/*
 * Resize the blockgroup grid to new dimensions by updating blockgroup sizes
 */
static void znr_gui_resize_grid(unsigned int new_zoom_level)
{
	int gw, zw;

	if (!znrg.grid_view)
		return;

	/* Update zoom level */
	znrg.zoom_level = new_zoom_level;

	/* Recalculate number of columns based on new blockgroup size */
	gw = gtk_widget_get_width(znrg.scroll_window);
	znr_gui_bg_da_size(&zw, NULL);
	znrg.nr_col = gw / zw;

	/* Update grid column count */
	gtk_grid_view_set_max_columns(GTK_GRID_VIEW(znrg.grid_view),
				      znrg.nr_col);
	gtk_grid_view_set_min_columns(GTK_GRID_VIEW(znrg.grid_view),
				      znrg.nr_col);

	/* Resize all currently visible drawing areas */
	if (znrg.drawing_areas)
		g_hash_table_foreach(znrg.drawing_areas,
				     znr_gui_resize_drawing_area, NULL);
}

/*
 * Zoom out: increase rows and columns (show more blockgroups).
 */
static void znr_gui_zoom_out_cb(GtkWidget *widget __attribute__((unused)),
				gpointer user_data __attribute__((unused)))
{
	unsigned int new_zoom_level;

	/* Already at max zoom out */
	if (znrg.zoom_level == ZNR_GUI_MAX_ZOOM_OUT)
		return;

	new_zoom_level = znrg.zoom_level - 2;

	/* Limit maximum grid size */
	if (new_zoom_level >= 2)
		znr_gui_resize_grid(new_zoom_level);
}

/*
 * Zoom in: decrease rows and columns (show fewer blockgroups).
 */
static void znr_gui_zoom_in_cb(GtkWidget *widget __attribute__((unused)),
			       gpointer user_data __attribute__((unused)))
{
	unsigned int new_zoom_level = znrg.zoom_level + 2;

	/* Limit minimum grid size */
	if (new_zoom_level <= 30)
		znr_gui_resize_grid(new_zoom_level);
}

static int znr_gui_get_first_bg_in_view(unsigned int *first_bg)
{
	GtkAdjustment *vadj;
	int first_row;
	int bgs_padding;
	int bgh;
	int row_pitch;

	znr_gui_bg_da_size(NULL, &bgh);
	row_pitch = bgh + ZNR_GUI_BLOCKGROUP_MARGINS;

	if (!znrg.scroll_window)
		return -EINVAL;

	vadj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(
                znrg.scroll_window));
	if (!vadj)
		return -EINVAL;

	first_row = gtk_adjustment_get_value(vadj) / row_pitch;
	*first_bg = first_row * znrg.nr_col;

	/*
	 * Add an extra row of blockgroups to be reported above the viewport,
	 * when scrolling with watch enabled, this avoids the write
	 * pointer spontaneosly spawning on blockgroups coming into view
	 */
	bgs_padding = *first_bg - znrg.nr_col;
	if (bgs_padding > 0)
		*first_bg = bgs_padding;
	return 0;
}

static void znr_gui_bg_refresh_done(GObject *source,
				    GAsyncResult *res,
				    gpointer user_data)
{
	GError *error = NULL;
	gpointer data = g_task_propagate_pointer(G_TASK(res), &error);

	g_assert(!data);
	g_assert(znrg.refresh_pending);
	znrg.refresh_pending = false;

	if (error) {
		znr_err("gui failed to refresh error\n");
		g_error_free(error);
		return;
	}

	znr_gui_update();
}

static inline void znr_gui_disable_watch(void)
{
	znrg.watch_ms = 0;
	if (znrg.watch_source) {
		g_source_remove(znrg.watch_source);
		znrg.watch_source = 0;
	}
	if (znrg.watch_toggle)
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(znrg.watch_toggle),
					     FALSE);
}

static void znr_gui_bg_watch_done(GObject *source,
					GAsyncResult *res,
					gpointer user_data)
{
	GError *error = NULL;
	gpointer data = g_task_propagate_pointer(G_TASK(res), &error);

	g_assert(!data);
	g_assert(znrg.watch_pending);
	znrg.watch_pending = false;

	if (error) {
		znr_err("gui error during watch\n");
		g_error_free(error);
		znr_gui_disable_watch();
		return;
	}

	znr_gui_update();

	/* Enqueue the next watch task, after the user specified delay */
	if (znrg.watch_ms)
		znrg.watch_source = g_timeout_add(znrg.watch_ms,
						  znr_gui_setup_refresh_task,
						  NULL);
}

static void znr_gui_bg_refresh_task(GTask *task,
				    gpointer source_object,
				    gpointer data,
				    GCancellable *cancellable)
{
	struct znr_gui_bg_report_info *bg_rep = data;
	int ret;

	/*
	 * If this takes a long time to return (i.e network delays), we could
	 * be out of sync with the viewport if the user is frantically scrolling
	 * up and down. Nothing we can do about that. We will eventually
	 * catch up.
	 */
	ret = znr_gui_report_bgs(bg_rep->starting_bg, bg_rep->nr_bgs);
	if (ret) {
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED,
					"Failed to report blockgroups");
		return;
	}

	g_task_return_pointer(task, NULL, NULL);
}

/*
 * Setup a watch task, @data must be heap allocated and free-able with
 * free().
 */
static gboolean znr_gui_setup_refresh_task(gpointer data)
{
	struct znr_gui_bg_report_info *bg_rep = data;
	GAsyncReadyCallback done = znr_gui_bg_refresh_done;
	unsigned int first_bg = 0;
	GTask *task;

	if (!bg_rep) {
		znrg.watch_source = 0;
		if (!znrg.watch_ms || znrg.watch_pending)
			return G_SOURCE_REMOVE;

		if (znr_gui_get_first_bg_in_view(&first_bg)) {
			znr_err("Failed to refresh local blockgroups\n");
			goto out_err;
		}

		if (znrg.visible_bgs_no > znr.nr_bgs) {
			znr_err("Invalid visible blockgroups number: %lld\n",
				znrg.visible_bgs_no);
			goto out_err;
		}

		bg_rep = calloc(1, sizeof(*bg_rep));
		if (!bg_rep) {
			znr_err("Out of memory for blockgroup report\n");
			goto out_err;
		}

		bg_rep->starting_bg = first_bg;
		bg_rep->nr_bgs = znrg.visible_bgs_no;
		done = znr_gui_bg_watch_done;
		znrg.watch_pending = true;
	} else {
		znrg.refresh_pending = true;
	}

	task = g_task_new(NULL, NULL, done, NULL);
	g_task_set_task_data(task, bg_rep, free);

	if (!bg_rep->keep_tabs)
		znr_gui_close_extents_dialog();
	g_task_run_in_thread(task, znr_gui_bg_refresh_task);
	g_object_unref(task);
	return G_SOURCE_REMOVE;

out_err:
	znr_gui_disable_watch();
	return G_SOURCE_REMOVE;
}

static void znr_gui_watch_cb(GtkWidget *widget,
			     gpointer user_data __attribute__((unused)))
{
	const char *str;
	char *end;
	unsigned long long ms;
	bool active = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(widget));

	if (!active) {
		znr_gui_disable_watch();
		return;
	}

	str = gtk_editable_get_text(GTK_EDITABLE(znrg.watch_ms_entry));
	errno = 0;
	ms = strtoull(str, &end, 10);
	if (errno || end == str || *end != '\0' || strchr(str, '-') ||
	    ms < ZNR_GUI_WATCH_MIN_MS || ms > UINT_MAX) {
		znr_gui_err("Invalid Input",
			    "Enter a valid period (%dms)", ZNR_GUI_WATCH_MIN_MS);
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(widget), FALSE);
		return;
	}

	znrg.watch_ms = ms;

	/*
	 * An in-flight watch task will reschedule itself when done, with
	 * the updated watch_ms
	 */
	if (!znrg.watch_pending && !znrg.watch_source)
		znr_gui_setup_refresh_task(NULL);
}

static void znr_gui_refresh_cb(GtkWidget *widget __attribute__((unused)),
			       gpointer user_data __attribute__((unused)))
{
	struct znr_gui_bg_report_info *bg_rep;

	if (znrg.refresh_pending)
		return;

	bg_rep = calloc(1, sizeof(struct znr_gui_bg_report_info));
        if (!bg_rep) {
                znr_err("Out of memory for blockgroup report\n");
                return;
        }

	bg_rep->starting_bg = 0;
	bg_rep->nr_bgs = znr.nr_bgs;
	znr_gui_setup_refresh_task(bg_rep);
}

static void znr_gui_show_bg_cb(GtkWidget *button __attribute__((unused)),
			       gpointer user_data __attribute__((unused)))
{
	const char *text;
	char *endptr;
	long bg_no;

	text = gtk_editable_get_text(GTK_EDITABLE(znrg.show_bg_entry));
	if (!text || !strlen(text))
		return;

	errno = 0;
	bg_no = strtol(text, &endptr, 10);
	if (errno == ERANGE || endptr == text || *endptr != '\0' ||
	    bg_no < 0 || (unsigned long long)bg_no >= znr.nr_bgs) {
		znr_gui_err("Invalid blockgroup number",
			    "Blockgroup: %s", text);
		gtk_editable_set_text(GTK_EDITABLE(znrg.show_bg_entry),
				      "");
		return;
	}

	gtk_grid_view_scroll_to(GTK_GRID_VIEW(znrg.grid_view), bg_no,
				GTK_LIST_SCROLL_FOCUS, NULL);
	gtk_editable_set_text(GTK_EDITABLE(znrg.show_bg_entry), "");

	/* When the grid updates, this blockgroup will be selected */
	znrg.show_bg = bg_no;
	znr_gui_update();
}

static void znr_gui_free_search_info(gpointer data)
{
	struct znr_gui_search_info *info = data;

	g_free(info->name);
	free(info->extents);
	free(info->extents_info);
	znr_fs_free_file(info->file);

	g_free(info);
}

/*
 * Compare two znr_extents by sector, to be used by qsort().
 * Returns 1 if a->sector > b->sector, 0 if a->sector == b->sector,
 * or -1 if a->sector < b->sector.
 */
static int znr_gui_ext_cmp(const void *a, const void *b)
{
	const struct znr_extent *left = a;
	const struct znr_extent *right = b;

	return (left->sector > right->sector) - (left->sector < right->sector);
}

/*
 * Using @key sector, binary search through a sorted array of file extents,
 * returning the index of the first extent with a sector that is greater than
 * or equal to the key but not greater than @limit sector.
 *
 * The @key should be the first sector of a blockgroup, and the @limit should
 * be the last sector of a blockgroup. If a matching extent is not found, -1
 * is returned.
 */
static ssize_t znr_gui_bsearch_ext(struct znr_extent *extents,
			       unsigned int nr_extents,
			       unsigned long long key,
			       unsigned long long limit)
{
	ssize_t low = 0;
	ssize_t high = nr_extents - 1;
	ssize_t first = -1;

	if (!extents || !nr_extents || key >= limit)
		return -1;

	while (low <= high) {
		ssize_t mid = low + (high - low) / 2;
		/*
		 * Keep searching the left for the *first* valid extent sector
		 * in the bg range
		 */
		if (extents[mid].sector >= key) {
			first = mid;
			high = mid - 1;
		} else {
			low = mid + 1;
		}
	}

	if (first >= 0 && extents[first].sector < limit)
		return first;

	return -1;
}

static void znr_gui_search_task(GTask *task,
				gpointer source_object,
				gpointer data,
				GCancellable *cancellable)
{
	struct znr_gui_search_info *info = data;
	struct znr_gui_bg_report_info *bg_rep;
	struct znr_fs_file *f = NULL;
	struct znr_extent *extents;
	unsigned int nr_extents;
	int ret;

	g_assert(info);
	g_assert(znrg.search_pending);

	ret = znr_fs_get_file_extents_by_path(info->name, &f, &extents,
					      &nr_extents);
	if (ret) {
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED,
					"File: %s/%s\nError: %s",
					znr.mnt_dir.f.path, info->name,
					strerror(errno));
		goto free;
	}

	info->extents = extents;
	info->nr_extents = nr_extents;
	info->file = f;

	info->extents_info = znr_gui_extent_info(extents, nr_extents, f);
	if (!info->extents_info) {
		znr_err("Failed to get extent information\n");
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED,
					"File: %s/%s\nError: Failed to get extent information",
					znr.mnt_dir.f.path, info->name);
		goto free;
	}

	/*
	 * The FS does not gaurentee any order, thus, sort the extents in
	 * ascending sector order, to allow binary search on extents when
	 * drawing blockgroups.
	 */
	qsort(info->extents, info->nr_extents, sizeof(struct znr_extent),
	      znr_gui_ext_cmp);

	/*
	 * Setup a full request if there aren't any outstanding, we want the
	 * blockgroup writepointers to be up to date when we draw extents. It
	 * is possible the extents draw first. But the blockgroup report done
	 * callback will eventually catch up.
	 */
	if (!znrg.refresh_pending) {
		bg_rep = calloc(1, sizeof(struct znr_gui_bg_report_info));
		if (!bg_rep) {
			znr_err("Out of memory for blockgroup report\n");
			g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED,
						"Out of memory for blockgroup report");
			goto free;
		}

		bg_rep->starting_bg = 0;
		bg_rep->nr_bgs = znr.nr_bgs;
		/*
		 * We don't want to close any tabs when searching files, as
		 * the file tab opened could be immediately closed by the
		 * blockgroup report task. Also, we are in a task context,
		 * we cannot safely operate on widgetes.
		 *
		 * Instead, allow the blockgroup grid to update slightly out
		 * of sync.
		 */
		bg_rep->keep_tabs = true;
		znr_gui_setup_refresh_task(bg_rep);
	}

	g_task_return_pointer(task, info, znr_gui_free_search_info);
	return;
free:
	znr_gui_free_search_info(info);
}

static void znr_gui_clear_file_search_entry(void)
{
	gtk_editable_set_text(GTK_EDITABLE(znrg.search_entry), "");
	znr_gui_update();
}

static void znr_gui_search_done(GObject *source,
				GAsyncResult *res,
				gpointer user_data)
{
	GError *error = NULL;
	struct znr_gui_extents_tab *tab;
	GtkTextBuffer *text_buffer;
	GtkTextIter iter;
	char tab_label[256];
	struct znr_gui_search_info *info =
		g_task_propagate_pointer(G_TASK(res), &error);

	g_assert(znrg.search_pending);
	znrg.search_pending = false;

	if (error) {
		znr_gui_clear_file_search_entry();
		znr_gui_err("File search failed",
			    "%s", error->message);
		g_error_free(error);
		return;
	}

	/* Set the extents information text. */
	text_buffer = gtk_text_buffer_new(NULL);
	gtk_text_buffer_get_start_iter(text_buffer, &iter);
	gtk_text_buffer_insert_markup(text_buffer, &iter, info->extents_info,
				      strlen(info->extents_info));

	/* Open the tab */
	snprintf(tab_label, sizeof(tab_label), "File %s", info->file->path);
	tab = znr_gui_add_extents_dialog_tab(tab_label, text_buffer);
	if (!tab) {
		znr_gui_free_search_info(info);
		return;
	}

	tab->file = info->file;
	tab->extents = info->extents;
	tab->nr_extents = info->nr_extents;

	/* Don't free the file, we keep a reference to it */
	free(info->extents_info);
	g_free(info->name);
	g_free(info);
}

static int znr_gui_setup_search_task(const char *path)
{
	GTask *task;
	struct znr_gui_search_info *info;
	GAsyncReadyCallback done = znr_gui_search_done;

	g_assert(path);

	if (znrg.search_pending) {
		znr_err("File search busy\n");
		return 1;
	}

	info = g_new0(struct znr_gui_search_info, 1);
	if (!info)
		return 1;

	/* This will be freed by the task */
	info->name = g_strndup(path, PATH_MAX);
	if (!info->name) {
		znr_err("Failed to allocate memory for file path\n");
		g_free(info);
		return 1;
	}

	znrg.search_pending = true;
	task = g_task_new(NULL, NULL, done, NULL);
	/*
	 * info will be freed by the done, as the task uses it to store
	 * extent info
	 */
	g_task_set_task_data(task, info, NULL);
	g_task_run_in_thread(task, znr_gui_search_task);
	g_object_unref(task);
	return 0;
}

static void znr_gui_search_file_cb(GtkWidget *button, gpointer user_data)
{
	const char *text;
	int ret;

	if (znrg.watch_ms || znrg.watch_pending || znrg.watch_source) {
		znr_gui_err("File search is disabled while watching\n",
			    NULL);
		return;
	}

	text = gtk_editable_get_text(GTK_EDITABLE(znrg.search_entry));
	if (!text || !strlen(text)) {
		znr_err("Invalid filename\n");
		return;
	}

	ret = znr_gui_setup_search_task(text);
	if (ret)
		znr_err("Failed to setup search task\n");
}

/* This should only be called when it is required to grow the drawing area */
static void znr_gui_grid_setup_cb(GtkListItemFactory *factory,
				  GtkListItem *list_item, gpointer user_data)
{
	GtkWidget *da = gtk_drawing_area_new();
	int zw, zh;

	znr_gui_bg_da_size(&zw, &zh);
	gtk_widget_set_size_request(da, zw, zh);

	gtk_widget_set_halign(da, GTK_ALIGN_FILL);
	gtk_widget_set_valign(da, GTK_ALIGN_FILL);
	gtk_widget_set_vexpand(da, TRUE);
	gtk_widget_set_hexpand(da, TRUE);

	gtk_list_item_set_child(list_item, da);
}

static void znr_gui_grid_bind_cb(GtkListItemFactory *factory,
				 GtkListItem *list_item, gpointer user_data)
{
	struct znr_gui_blockgroup *gui_bg = NULL;
	struct _znr_gui_bg_item *bg_item;
	GtkWidget *da;
	GtkEventController *ctrl;
	GtkGesture *gesture;

	bg_item = ZNR_BLOCKGROUP_ITEM(gtk_list_item_get_item(list_item));
	da = gtk_list_item_get_child(list_item);

	gui_bg = g_object_get_data(G_OBJECT(da), "blockgroup_data");
	if (!gui_bg) {
		/* First time binding */
		gui_bg = g_new0(struct znr_gui_blockgroup, 1);
		gui_bg->da = da;
		g_object_set_data_full(G_OBJECT(da), "blockgroup_data",
				       gui_bg, g_free);

		/* Setup event handlers */
		ctrl = gtk_event_controller_motion_new();
		gtk_widget_add_controller(da,
					  GTK_EVENT_CONTROLLER(ctrl));

		g_signal_connect(ctrl, "enter",
				 G_CALLBACK(znr_gui_bg_enter_cb),
				 gui_bg);
		g_signal_connect(ctrl, "leave",
				 G_CALLBACK(znr_gui_bg_leave_cb),
				 gui_bg);

		gesture = gtk_gesture_click_new();
		gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gesture),
					      GDK_BUTTON_PRIMARY);
		gtk_widget_add_controller(da, GTK_EVENT_CONTROLLER(gesture));
		g_signal_connect(gesture, "pressed",
				 G_CALLBACK(znr_gui_click_bg_cb),
				 gui_bg);
	}

	/* Update blockgroup data for current item */
	gui_bg->bg_no = bg_item->bg_no;
	gui_bg->bg = bg_item->bg;
	gui_bg->hovered = false;

	/* Track drawing area for updates */
	if (znrg.drawing_areas) {
		g_hash_table_insert(znrg.drawing_areas, da, da);
		znrg.visible_bgs_no++;
	}
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(da),
				       znr_gui_bg_draw_cb,
				       gui_bg,
				       NULL);
}

static void znr_gui_grid_unbind_cb(GtkListItemFactory *factory,
				      GtkListItem *list_item,
				      gpointer user_data)
{
	GtkWidget *da = gtk_list_item_get_child(list_item);

	if (!da)
		return;

	/* Remove from tracking hash table */
	if (znrg.drawing_areas) {
		g_hash_table_remove(znrg.drawing_areas, da);
		if (znrg.visible_bgs_no > 0)
			znrg.visible_bgs_no--;
	}

	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(da), NULL, NULL, NULL);
}

static GtkWidget *znr_gui_create_grid(void)
{
	GtkListItemFactory *factory;
	struct _znr_gui_bg_item *bg_item;
	GtkSelectionModel *selection;
	GtkWidget *grid_view;
	unsigned int i;

	/* Initialize hash table for tracking drawing areas */
	if (znrg.drawing_areas) {
		g_hash_table_destroy(znrg.drawing_areas);
		znrg.visible_bgs_no = 0;
	}
	znrg.drawing_areas = g_hash_table_new(g_direct_hash, g_direct_equal);

	/* Create a blockgroup g_list */
	znrg.bg_list = g_list_store_new(ZNR_TYPE_BLOCKGROUP_ITEM);
	for (i = 0; i < znr.nr_bgs; ++i) {
		bg_item = znr_gui_bg_item_new(i, &znr.bgs[i]);
		g_list_store_append(znrg.bg_list, bg_item);
		g_object_unref(bg_item);
	}

	/* Use no_selection otherwise we see blockgroup 0 selected on start */
	selection = GTK_SELECTION_MODEL(gtk_no_selection_new(G_LIST_MODEL(znrg.bg_list)));

	/* Setup widget behavior */
	factory = gtk_signal_list_item_factory_new();
	g_signal_connect(factory, "setup",
			 G_CALLBACK(znr_gui_grid_setup_cb), NULL);
	g_signal_connect(factory, "bind",
			 G_CALLBACK(znr_gui_grid_bind_cb), NULL);
	g_signal_connect(factory, "unbind",
			 G_CALLBACK(znr_gui_grid_unbind_cb), NULL);

	/* Create grid view */
	grid_view = gtk_grid_view_new(selection, factory);
	gtk_grid_view_set_max_columns(GTK_GRID_VIEW(grid_view), znrg.nr_col);
	gtk_grid_view_set_min_columns(GTK_GRID_VIEW(grid_view), znrg.nr_col);

	/* Make grid fit window */
	gtk_widget_set_halign(grid_view, GTK_ALIGN_FILL);
	gtk_widget_set_valign(grid_view, GTK_ALIGN_FILL);
	gtk_widget_set_hexpand(grid_view, TRUE);
	gtk_widget_set_vexpand(grid_view, TRUE);

	return grid_view;
}

/*
 * Called when the user resizes the window, adjusts the number of columns
 * accordingly
 */
static void window_size_changed_cb(GObject *object,
				   GParamSpec *pspec __attribute__((unused)),
				   gpointer user_data __attribute__((unused)))
{
	GtkWidget *widget = GTK_WIDGET(object);
	unsigned int w = gtk_widget_get_width(widget);
	int bg_da_w = 0;
	unsigned int max_cols;

	znr_gui_bg_da_size(&bg_da_w, NULL);
	if (!bg_da_w || !w)
		return;
	/*
	 * Max cols we can fit into the current window without horizontal
	 * scrolling
	 */
	max_cols = w / bg_da_w;
	max_cols = max_cols > 1 ? max_cols - 1 : max_cols;

	if (max_cols != znrg.nr_col) {
		znrg.nr_col = max_cols;
		gtk_grid_view_set_max_columns(GTK_GRID_VIEW(znrg.grid_view),
					      znrg.nr_col);
		gtk_grid_view_set_min_columns(GTK_GRID_VIEW(znrg.grid_view),
					      znrg.nr_col);
	}
}

static void znr_gui_create_app(GtkApplication *app, gpointer user_data)
{
	GtkWidget *top_vbox, *vbox, *frame, *hbox, *scroll_window, *bottom_row;
	GtkWidget *label, *da, *entry, *search_button;
	GtkWidget *zoom_label, *zoom_out_button, *zoom_in_button;
	GtkWidget *refresh_button, *watch_toggle;
	GtkCssProvider *css_provider;
	char str[512];
	int n;

	/* Load CSS */
	css_provider = gtk_css_provider_new();
	gtk_css_provider_load_from_string(css_provider, znr_gui_css_data);
	gtk_style_context_add_provider_for_display(gdk_display_get_default(),
				GTK_STYLE_PROVIDER(css_provider),
				GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
	g_object_unref(css_provider);

	if (znrg.window)
		return;

	/* Get colors */
	gdk_rgba_parse(&znrg.color_conv, "#fa3bdd");
	gdk_rgba_parse(&znrg.color_seq, "#50e00d");
	gdk_rgba_parse(&znrg.color_seqw, "#f8061a");
	gdk_rgba_parse(&znrg.color_delta, "Orange");
	gdk_rgba_parse(&znrg.color_text, "Black");
	gdk_rgba_parse(&znrg.color_jz, "Indigo");
	gdk_rgba_parse(&znrg.color_extent, "Gold");
	/* Metadata bgs default to the colour of the backing zone type */
	znrg.color_meta = znrg.color_seq;
	gdk_rgba_parse(&znrg.color_metaw, "#0a49d6");

	znrg.window = gtk_application_window_new(app);
	gtk_window_set_title(GTK_WINDOW(znrg.window), "Zonar");

	g_signal_connect(znrg.window, "notify::default-width",
			 G_CALLBACK(window_size_changed_cb), NULL);

	/* Top vbox */
	top_vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_window_set_child(GTK_WINDOW(znrg.window), top_vbox);

	/* Create a top frame */
	n = snprintf(str, sizeof(str) - 1,
		     "<b>%s</b> at <b>%s</b> (%u blockgroups) on <b>%s</b> ",
		     znr.mnt_dir.f.fs->name,
		     znr.mnt_dir.f.path, znr.nr_bgs,
		     znr.dev_path);
	if (!znr.nr_conv_zones)
		snprintf(str + n, sizeof(str) - (n + 1),
			 "(%u sequential zones)",
			 znr.nr_zones);
	else
		snprintf(str + n, sizeof(str) - (n + 1),
			 "(%u zones, %u conventional zones, %u sequential zones)",
			 znr.nr_zones, znr.nr_conv_zones,
			 znr.nr_zones - znr.nr_conv_zones);
	frame = gtk_frame_new(str);
	gtk_box_append(GTK_BOX(top_vbox), frame);
	gtk_label_set_use_markup(GTK_LABEL(gtk_frame_get_label_widget(GTK_FRAME(frame))),
				 TRUE);
	gtk_frame_set_label_align(GTK_FRAME(frame), 0.01);
	gtk_widget_set_margin_top(frame, 10);
	gtk_widget_set_margin_bottom(frame, 5);

	/*
	 * vbox for 2 hboxes: one for grid, legend and scroll window, another
	 * for zoom and refresh.
	 */
	vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
	gtk_widget_set_margin_start(top_vbox, 10);
	gtk_widget_set_margin_end(top_vbox, 10);
	gtk_widget_set_margin_top(top_vbox, 10);
	gtk_widget_set_margin_bottom(top_vbox, 10);
	gtk_frame_set_child(GTK_FRAME(frame), vbox);

	/* Legend space */
	hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_set_halign(hbox, GTK_ALIGN_END);

	/* Legend drawing area */
	da = gtk_drawing_area_new();
	gtk_widget_set_size_request(da, 800, 14);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(da),
			znr_gui_draw_legend_cb, NULL, NULL);
	gtk_box_append(GTK_BOX(hbox), da);
	gtk_box_append(GTK_BOX(vbox), hbox);

	/* hbox for grid and scroll window */
	hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_box_append(GTK_BOX(vbox), hbox);

	/* Add a scrollable grid */
	scroll_window = gtk_scrolled_window_new();
	gtk_widget_set_margin_start(scroll_window, 10);
	gtk_widget_set_margin_end(scroll_window, 10);
	gtk_widget_set_margin_top(scroll_window, 10);
	gtk_widget_set_margin_bottom(scroll_window, 10);
	gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroll_window),
						   400);

	/*
	 * Use the natural size of the child (grid), and allow the scroll
	 * window to fill and expand relative to it's parent
	 */
	gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(scroll_window),
						  -1);
	gtk_scrolled_window_set_propagate_natural_width(GTK_SCROLLED_WINDOW(scroll_window),
							TRUE);
        gtk_widget_set_halign(scroll_window, GTK_ALIGN_FILL);
        gtk_widget_set_vexpand(scroll_window, TRUE);
        gtk_widget_set_hexpand(scroll_window, TRUE);

	gtk_scrolled_window_set_has_frame(GTK_SCROLLED_WINDOW(scroll_window),
					  true);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll_window),
                                       GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_box_append(GTK_BOX(hbox), scroll_window);

	znrg.scroll_window = scroll_window;

	/* Create scrollable grid view */
	znrg.grid_view = znr_gui_create_grid();
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll_window),
				      znrg.grid_view);


	/* hbox for zoom and refresh button */
	hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
	gtk_widget_set_margin_start(hbox, 10);
	gtk_widget_set_margin_end(hbox, 10);
	gtk_widget_set_margin_bottom(hbox, 20);
	gtk_widget_set_vexpand(hbox, FALSE);
	gtk_box_append(GTK_BOX(vbox), hbox);
	gtk_widget_set_halign(hbox, GTK_ALIGN_CENTER);

	/* Zoom controls label */
	zoom_label = gtk_label_new("Zoom:");
	gtk_box_append(GTK_BOX(hbox), zoom_label);

	/* Zoom out button */
	zoom_out_button = gtk_button_new_with_label("-");
	gtk_widget_set_tooltip_text(zoom_out_button,
				    "Zoom Out (Show more blockgroups)");
	gtk_box_append(GTK_BOX(hbox), zoom_out_button);
	g_signal_connect(zoom_out_button, "clicked",
			 G_CALLBACK(znr_gui_zoom_out_cb), NULL);

	/* Zoom in button */
	zoom_in_button = gtk_button_new_with_label("+");
	gtk_widget_set_tooltip_text(zoom_in_button,
				    "Zoom In (Show less blockgroups)");
	gtk_box_append(GTK_BOX(hbox), zoom_in_button);
	g_signal_connect(zoom_in_button, "clicked",
			 G_CALLBACK(znr_gui_zoom_in_cb), NULL);

	/* Refresh button */
	refresh_button = gtk_button_new_with_label("Refresh");
	gtk_widget_set_tooltip_text(refresh_button,
				    "Refresh blockgroups display");
	gtk_box_append(GTK_BOX(hbox), refresh_button);
	g_signal_connect(refresh_button, "clicked",
			 G_CALLBACK(znr_gui_refresh_cb), NULL);

	/* Blockgroup navigation label */
	snprintf(str, sizeof(str) - 1, "<b>Jump to blockgroup</b>");
	label = gtk_label_new(NULL);
	gtk_label_set_markup(GTK_LABEL(label), str);
	gtk_widget_set_margin_start(label, 10);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0);
	gtk_box_append(GTK_BOX(hbox), label);

	/* Blockgroup navigation text entry */
	entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(entry),
			"Enter blockgroup number...");
	gtk_widget_set_hexpand(entry, FALSE);
	gtk_widget_set_margin_end(entry, 10);
	gtk_box_append(GTK_BOX(hbox), entry);
	g_signal_connect(entry, "activate",
			 G_CALLBACK(znr_gui_show_bg_cb), NULL);
	znrg.show_bg_entry = entry;

	/* Go to blockgroup button */
	search_button = gtk_button_new_with_label("Show");
	gtk_box_append(GTK_BOX(hbox), search_button);
	g_signal_connect(search_button, "clicked",
			 G_CALLBACK(znr_gui_show_bg_cb), NULL);

	/* Watch delay entry */
	entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "delay (ms)");
	gtk_widget_set_tooltip_text(entry, "Watch update delay (ms)");
	gtk_widget_set_hexpand(entry, FALSE);
	gtk_widget_set_margin_start(entry, 10);
	gtk_box_append(GTK_BOX(hbox), entry);
	znrg.watch_ms_entry = entry;

	/* Watch toggle */
	watch_toggle = gtk_toggle_button_new_with_label("Watch");
	gtk_widget_set_tooltip_text(watch_toggle, "Toggle watch");
	gtk_widget_add_css_class(watch_toggle, "watch");
	gtk_box_append(GTK_BOX(hbox), watch_toggle);
	znrg.watch_toggle = watch_toggle;
	g_object_add_weak_pointer(G_OBJECT(watch_toggle),
				  (gpointer *)&znrg.watch_toggle);
	g_signal_connect(watch_toggle, "toggled", G_CALLBACK(znr_gui_watch_cb),
			 NULL);

	/* Bottom Row */
	bottom_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_box_append(GTK_BOX(top_vbox), bottom_row);

	/* Hover overview */
	frame = gtk_frame_new("<b>Blockgroup Status</b>");
	gtk_label_set_use_markup(GTK_LABEL(gtk_frame_get_label_widget(GTK_FRAME(frame))),
				 TRUE);
	gtk_frame_set_label_align(GTK_FRAME(frame), 0.01);
	gtk_box_append(GTK_BOX(bottom_row), frame);

	hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
	gtk_widget_set_margin_start(hbox, 10);
	gtk_widget_set_margin_end(hbox, 10);
	gtk_widget_set_margin_top(hbox, 10);
	gtk_widget_set_margin_bottom(hbox, 10);
	gtk_frame_set_child(GTK_FRAME(frame), hbox);

	entry = gtk_entry_new();
	gtk_editable_set_editable(GTK_EDITABLE(entry), FALSE);
	gtk_entry_set_placeholder_text(GTK_ENTRY(entry),
				       "Hover on a blockgroup...");
	gtk_widget_set_hexpand(entry, TRUE);
	gtk_widget_set_halign(entry, GTK_ALIGN_FILL);
	gtk_box_append(GTK_BOX(hbox), entry);
	znrg.bg_status = entry;

	/* File search frame */
	frame = gtk_frame_new("<b>Search File</b>");
	gtk_label_set_use_markup(GTK_LABEL(gtk_frame_get_label_widget(GTK_FRAME(frame))),
				 TRUE);
	gtk_frame_set_label_align(GTK_FRAME(frame), 0.01);
	gtk_box_append(GTK_BOX(bottom_row), frame);
	gtk_widget_set_hexpand(frame, FALSE);
	gtk_widget_set_halign(frame, GTK_ALIGN_END);

	/* Input entry and button */
	hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
	gtk_widget_set_margin_start(hbox, 10);
	gtk_widget_set_margin_end(hbox, 10);
	gtk_widget_set_margin_top(hbox, 10);
	gtk_widget_set_margin_bottom(hbox, 10);
	gtk_frame_set_child(GTK_FRAME(frame), hbox);

	/* FS mount path label */
	snprintf(str, sizeof(str) - 1, "<b>%s/</b>", znr.mnt_dir.f.path);
	label = gtk_label_new(NULL);
	gtk_label_set_markup(GTK_LABEL(label), str);
	gtk_widget_set_margin_start(label, 10);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0);
	gtk_box_append(GTK_BOX(hbox), label);

	/* Text entry */
	entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(entry),
			"Enter file path (relative to mount point)...");
	gtk_widget_set_hexpand(entry, TRUE);
	gtk_widget_set_margin_end(entry, 10);
	gtk_box_append(GTK_BOX(hbox), entry);
	g_signal_connect(entry, "activate",
			 G_CALLBACK(znr_gui_search_file_cb), NULL);
	znrg.search_entry = entry;

	/* Search button */
	search_button = gtk_button_new_with_label("Search");
	gtk_box_append(GTK_BOX(hbox), search_button);
	g_signal_connect(search_button, "clicked",
			 G_CALLBACK(znr_gui_search_file_cb), NULL);

	gtk_window_present(GTK_WINDOW(znrg.window));

	znr_gui_update();
}

static void znr_gui_destroy(void)
{
	znr_gui_close_extents_dialog();
	znr_gui_disable_watch();

	/* Cleanup drawing areas hash table */
	if (znrg.drawing_areas) {
		g_hash_table_destroy(znrg.drawing_areas);
		znrg.drawing_areas = NULL;
	}

	/* Cleanup signal handling resources */
	if (znrg.gio_channel) {
		g_io_channel_unref(znrg.gio_channel);
		znrg.gio_channel = NULL;
	}

	/* Close signal pipe file descriptors */
	if (znrg.sig_pipe[0] >= 0) {
		close(znrg.sig_pipe[0]);
		znrg.sig_pipe[0] = -1;
	}

	if (znrg.sig_pipe[1] >= 0) {
		close(znrg.sig_pipe[1]);
		znrg.sig_pipe[1] = -1;
	}
}

/*
 * Signal handling.
 */
static gboolean znr_gui_process_signal(GIOChannel *source,
				GIOCondition condition, gpointer user_data)
{
	GtkApplication *app = user_data;
	char buf[32];
	ssize_t size;

	if (condition & G_IO_IN) {
		size = read(g_io_channel_unix_get_fd(source), buf, sizeof(buf));
		if (size > 0) {
			/* Got signal */
			g_application_quit(G_APPLICATION(app));
			return TRUE;
		}
	}

	return FALSE;
}

static void znr_svr_exited(GPid pid, gint status, gpointer user_data)
{
	GtkApplication *app = user_data;

	if (WIFEXITED(status)) {
		znr_err("zonar_srv exited with status %d\n",
			WEXITSTATUS(status));
	} else if (WIFSIGNALED(status)) {
		znr_err("zonar_srv terminated by signal %d\n",
			WTERMSIG(status));
	}
	g_application_quit(G_APPLICATION(app));
}

static void znr_gui_sig_handler(int sig)
{
	/* Propagate signal through the pipe */
	if (write(znrg.sig_pipe[1], &sig, sizeof(int)) < 0)
		znr_err("Signal %d processing failed\n", sig);
}

static void znr_gui_set_signal_handlers(GtkApplication *app)
{
	long fd_flags;
	int ret;

	ret = pipe(znrg.sig_pipe);
	if (ret < 0) {
		znr_err("pipe failed (%s)\n", strerror(errno));
		exit(1);
	}

	fd_flags = fcntl(znrg.sig_pipe[1], F_GETFL);
	if (fd_flags < 0) {
		znr_err("Read descriptor flags failed (%s)\n",
			strerror(errno));
		exit(1);
	}
	ret = fcntl(znrg.sig_pipe[1], F_SETFL, fd_flags | O_NONBLOCK);
	if (ret < 0) {
		znr_err("Write descriptor flags failed (%s)\n",
			strerror(errno));
		exit(1);
	}

	/* Install the unix signal handler */
	signal(SIGINT, znr_gui_sig_handler);
	signal(SIGQUIT, znr_gui_sig_handler);
	signal(SIGTERM, znr_gui_sig_handler);

	/* Convert the reading end of the pipe into a GIOChannel */
	znrg.gio_channel = g_io_channel_unix_new(znrg.sig_pipe[0]);
	g_io_channel_set_encoding(znrg.gio_channel, NULL, NULL);
	g_io_channel_set_flags(znrg.gio_channel,
			       g_io_channel_get_flags(znrg.gio_channel) |
			       G_IO_FLAG_NONBLOCK,
			       NULL);
	g_io_add_watch(znrg.gio_channel,
		       G_IO_IN | G_IO_PRI,
		       znr_gui_process_signal, app);

	if (znr.pid)
		g_child_watch_add(znr.pid, znr_svr_exited, app);
}

int znr_gui_run(void)
{
	GtkApplication *app;
	int ret;

	memset(&znrg, 0, sizeof(znrg));
	znrg.sig_pipe[0] = -1;
	znrg.sig_pipe[1] = -1;

	/* Set blockgroup grid defaults. */
	if (!znrg.nr_col && znr.nr_bgs < 100)
		znrg.nr_col = sqrt(znr.nr_bgs);
	if (!znrg.nr_col)
		znrg.nr_col = 8;
	znrg.nr_col_min = znrg.nr_col;

	znrg.zoom_level = ZNR_GUI_MAX_ZOOM_OUT;
	znrg.show_bg = UINT_MAX;

	/* Create the main window */
	adw_init();
	app = gtk_application_new("com.wdc.zonar", G_APPLICATION_DEFAULT_FLAGS);
	g_signal_connect(app, "activate", G_CALLBACK(znr_gui_create_app),
			 NULL);

	znr_gui_set_signal_handlers(app);

	/*
	 * Run the GUI. We do not pass the command line args as handling of
	 * file opening is done here already, without GTK
	 * (G_APPLICATION_HANDLES_OPEN)
	 */
	ret = g_application_run(G_APPLICATION(app), 0, NULL);
	/* Let inflight I/O finish, no further queue ups before exit */
	znr_gui_disable_watch();
	g_mutex_lock(&znrg_io_lock);

	g_object_unref(app);
	znr_gui_destroy();

	return ret;
}
