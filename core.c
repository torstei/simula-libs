/* core.c -- the display core of simwin, on SDL3, cairo and Pango.

   Copyright (C) 2026 Torstein Tauno Svendsen

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 2 of the License, or
   (at your option) any later version.

   Windows are lightweight: a top-level window is an SDL window with a
   cairo backing surface, and subwindows are rectangles in it, with
   borders, stacking, clipping by children, event propagation to ancestors
   and implicit pointer grabs.  Each window has a Simula procedure that
   receives its events as (kind, x, y, detail, ch); events are queued and
   delivered one at a time by sw_pump, so a handler may itself pump events.

   Integer parameters are declared long: cim passes Simula integers as long
   through unprototyped declarations.  Texts arrive as a pointer to their
   first character and a length.  */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <math.h>
#include <SDL3/SDL.h>
#include <pango/pangocairo.h>
#include <cim-callback.h>

#define ROOT_ID 1

/* Event kinds, as delivered to the windows' handlers.  */
enum
  {
    SW_REFRESH = 1, SW_BUTTON_DOWN, SW_BUTTON_UP, SW_MOTION, SW_ENTER,
    SW_LEAVE, SW_KEY, SW_RESIZE, SW_ALARM, SW_CLOSE
  };

#define SW_MASK(kind) (1L << (kind))

/* Drawing modes.  */
#define GXcopy 3
#define GXxor 6
enum { SW_DRAW = 0, SW_XOR = 1, SW_SELECT = 2 };

typedef struct wt_win wt_win;

struct wt_win
  {
    long id;
    wt_win *parent, *first, *last, *next, *prev;  /* children bottom to top */
    int x, y, w, h, bw;
    unsigned long border_pixel, bg_pixel;
    long bg_pixmap;
    int mapped, override_redirect, destroyed;
    long event_mask, cursor;
    char *title;
    cim_callback handler;

    /* Top-level windows only.  */
    SDL_Window *sdl;
    SDL_Renderer *ren;
    SDL_Texture *tex;
    cairo_surface_t *surf;
    int pw, ph, dirty;
    float scale;
  };

typedef struct
  {
    long id;
    int w, h, depth;
    cairo_surface_t *surf;	/* A8 for depth 1, RGB24 or ARGB32 otherwise */
  }
wt_pixmap;

/* The state one drawing operation is done with.  */
typedef struct
  {
    unsigned long fg, bg;
    int function, line_width, stippled, include_inferiors, invert;
    long stipple, font, clip_mask;
    int clip_x, clip_y;
  }
wt_gc;

typedef struct
  {
    long fid;
    PangoFontDescription *desc;
    int ascent, descent, maxw, minw;
    int width[256];
  }
wt_font;

typedef struct
  {
    int kind;
    long window;
    int x, y, detail, ch;
  }
wt_event;

enum { OBJ_NONE, OBJ_WIN, OBJ_PIXMAP };

typedef struct
  {
    int kind;
    void *p;
  }
wt_obj;

static wt_obj *objs;
static long nobjs, cap_objs;

static wt_font **fonts;
static long nfonts;

static wt_win root_win;

#define QUEUE_SIZE 8192
static wt_event queue[QUEUE_SIZE];
static int q_head, q_len;
static int delivered;

static wt_win *pointer_top;	/* top-level under the pointer */
static float pointer_x, pointer_y;	/* in pointer_top's coordinates */
static wt_win *pointer_win;	/* deepest window under the pointer */
static wt_win *grab_win;
static int grab_implicit;
static unsigned buttons_down;
static wt_win *focus_top;
static wt_win *last_input_top;
static wt_win *focus_win;	/* gets the keys of its top-level window */

#define MAX_ALARMS 256
static struct { long window; Uint64 deadline; } alarms[MAX_ALARMS];
static int nalarms;

static PangoContext *pango_ctx;
static SDL_Cursor *cursors[3];

#define SELECTION_RGB 0xc6ddf7

long sw_display_width (void);
long sw_display_height (void);

/* ------------------------------------------------------------------ */
/* Object table                                                        */

static long new_id (int kind, void *p)
{
  if (nobjs == cap_objs)
    {
      cap_objs = cap_objs ? cap_objs * 2 : 256;
      objs = realloc (objs, cap_objs * sizeof *objs);
      if (objs == NULL)
	{
	  fprintf (stderr, "simwin: out of memory\n");
	  exit (1);
	}
    }
  if (nobjs < 2)
    {
      nobjs = 2;
    }
  objs[nobjs].kind = kind;
  objs[nobjs].p = p;
  return nobjs++;
}

static wt_win *win_of (long id)
{
  if (id == ROOT_ID)
    {
      return &root_win;
    }
  if (id > ROOT_ID && id < nobjs && objs[id].kind == OBJ_WIN)
    {
      return objs[id].p;
    }
  return NULL;
}

static wt_pixmap *pixmap_of (long id)
{
  if (id > ROOT_ID && id < nobjs && objs[id].kind == OBJ_PIXMAP)
    {
      return objs[id].p;
    }
  return NULL;
}

static int is_top (wt_win *w)
{
  return w->parent == &root_win;
}

static wt_win *top_of (wt_win *w)
{
  while (w != NULL && w->parent != &root_win)
    {
      w = w->parent;
    }
  return w;
}

static int viewable (wt_win *w)
{
  if (w == NULL || w == &root_win || w->destroyed)
    {
      return 0;
    }
  for (; w != &root_win; w = w->parent)
    {
      if (!w->mapped)
	{
	  return 0;
	}
    }
  return 1;
}

/* A popup has no window manager frame, so its own border is drawn inside
   its SDL window; other top-level windows show no border.  */
static int top_border (wt_win *t)
{
  return t->override_redirect ? t->bw : 0;
}

/* Content origin of w in its top-level's coordinates.  */
static void abs_origin (wt_win *w, int *ax, int *ay)
{
  int x = 0, y = 0;

  for (; !is_top (w); w = w->parent)
    {
      x += w->x + w->bw;
      y += w->y + w->bw;
    }
  *ax = x + top_border (w);
  *ay = y + top_border (w);
}

static void outer_rect (wt_win *w, cairo_rectangle_int_t *r)
{
  int ax, ay;

  abs_origin (w, &ax, &ay);
  r->x = ax - w->bw;
  r->y = ay - w->bw;
  r->width = w->w + 2 * w->bw;
  r->height = w->h + 2 * w->bw;
}

static void subtract_higher_siblings (cairo_region_t *reg, wt_win *w)
{
  wt_win *s;
  cairo_rectangle_int_t r;

  for (s = w->next; s != NULL; s = s->next)
    {
      if (s->mapped && !s->destroyed)
	{
	  outer_rect (s, &r);
	  cairo_region_subtract_rectangle (reg, &r);
	}
    }
}

/* The part of w's content area, children included, not hidden by an
   ancestor's edge or a higher sibling of w or of an ancestor.  */
static cairo_region_t *visible_region (wt_win *w)
{
  cairo_region_t *reg, *pv;
  cairo_rectangle_int_t r;
  int ax, ay;

  if (is_top (w))
    {
      r.x = r.y = top_border (w);
      r.width = w->w;
      r.height = w->h;
      return cairo_region_create_rectangle (&r);
    }
  abs_origin (w, &ax, &ay);
  r.x = ax;
  r.y = ay;
  r.width = w->w;
  r.height = w->h;
  reg = cairo_region_create_rectangle (&r);
  pv = visible_region (w->parent);
  cairo_region_intersect (reg, pv);
  cairo_region_destroy (pv);
  subtract_higher_siblings (reg, w);
  return reg;
}

static void subtract_children (cairo_region_t *reg, wt_win *w)
{
  wt_win *c;
  cairo_rectangle_int_t r;

  for (c = w->first; c != NULL; c = c->next)
    {
      if (c->mapped && !c->destroyed)
	{
	  outer_rect (c, &r);
	  cairo_region_subtract_rectangle (reg, &r);
	}
    }
}

static cairo_region_t *border_region (wt_win *w)
{
  cairo_region_t *reg, *pv;
  cairo_rectangle_int_t r;
  int ax, ay;

  outer_rect (w, &r);
  reg = cairo_region_create_rectangle (&r);
  abs_origin (w, &ax, &ay);
  r.x = ax;
  r.y = ay;
  r.width = w->w;
  r.height = w->h;
  cairo_region_subtract_rectangle (reg, &r);
  pv = visible_region (w->parent);
  cairo_region_intersect (reg, pv);
  cairo_region_destroy (pv);
  subtract_higher_siblings (reg, w);
  return reg;
}

/* Window edges must fall on whole device pixels, also at fractional
   scales, or repainting a window leaves partly covered edge pixels.  */
static void clip_to_region (cairo_t *cr, cairo_region_t *reg)
{
  int i, n = cairo_region_num_rectangles (reg);
  cairo_rectangle_int_t r;
  cairo_antialias_t aa = cairo_get_antialias (cr);

  for (i = 0; i < n; i++)
    {
      cairo_region_get_rectangle (reg, i, &r);
      cairo_rectangle (cr, r.x, r.y, r.width, r.height);
    }
  cairo_set_antialias (cr, CAIRO_ANTIALIAS_NONE);
  cairo_clip (cr);
  cairo_set_antialias (cr, aa);
}

static void set_pixel_source (cairo_t *cr, unsigned long pix)
{
  cairo_set_source_rgb (cr, ((pix >> 16) & 0xff) / 255.0,
			((pix >> 8) & 0xff) / 255.0, (pix & 0xff) / 255.0);
}

/* ------------------------------------------------------------------ */
/* Events                                                              */

static void enqueue (wt_event *e)
{
  if (q_len == QUEUE_SIZE)
    {
      return;
    }
  queue[(q_head + q_len) % QUEUE_SIZE] = *e;
  q_len++;
}

static void send_simple (wt_win *w, int kind, long mask)
{
  wt_event e;

  if (w == NULL || w == &root_win || !(w->event_mask & mask))
    {
      return;
    }
  memset (&e, 0, sizeof e);
  e.kind = kind;
  e.window = w->id;
  if (kind == SW_RESIZE)
    {
      e.x = w->w;
      e.y = w->h;
    }
  enqueue (&e);
}

static void mark_dirty (wt_win *w)
{
  wt_win *t = top_of (w);

  if (t != NULL)
    {
      t->dirty = 1;
    }
}

static void fill_background (wt_win *w, cairo_region_t *reg)
{
  wt_win *t = top_of (w);
  wt_pixmap *bp;
  cairo_t *cr;
  int ax, ay;

  if (t == NULL || t->surf == NULL)
    {
      return;
    }
  cr = cairo_create (t->surf);
  clip_to_region (cr, reg);
  bp = pixmap_of (w->bg_pixmap);
  if (bp != NULL)
    {
      cairo_pattern_t *pat;
      cairo_matrix_t m;

      abs_origin (w, &ax, &ay);
      pat = cairo_pattern_create_for_surface (bp->surf);
      cairo_pattern_set_extend (pat, CAIRO_EXTEND_REPEAT);
      cairo_matrix_init_translate (&m, -ax, -ay);
      cairo_pattern_set_matrix (pat, &m);
      cairo_set_source (cr, pat);
      cairo_pattern_destroy (pat);
    }
  else
    {
      set_pixel_source (cr, w->bg_pixel);
    }
  cairo_paint (cr);
  cairo_destroy (cr);
  mark_dirty (w);
}

static void draw_border (wt_win *w)
{
  wt_win *t = top_of (w);
  cairo_region_t *reg;
  cairo_t *cr;

  if (w->bw <= 0 || t == NULL || t->surf == NULL
      || (is_top (w) && !top_border (w)))
    {
      return;
    }
  if (is_top (w))
    {
      cairo_rectangle_int_t r = { 0, 0, w->w + 2 * w->bw, w->h + 2 * w->bw };

      reg = cairo_region_create_rectangle (&r);
      r.x = r.y = w->bw;
      r.width = w->w;
      r.height = w->h;
      cairo_region_subtract_rectangle (reg, &r);
    }
  else
    {
      reg = border_region (w);
    }
  cr = cairo_create (t->surf);
  clip_to_region (cr, reg);
  set_pixel_source (cr, w->border_pixel);
  cairo_paint (cr);
  cairo_destroy (cr);
  cairo_region_destroy (reg);
  mark_dirty (w);
}

/* Clears a viewable window and its viewable descendants to their
   backgrounds, draws their borders and sends each an SW_REFRESH.  */
static void expose_tree (wt_win *w)
{
  cairo_region_t *reg;
  wt_win *c;

  if (!viewable (w))
    {
      return;
    }
  reg = visible_region (w);
  subtract_children (reg, w);
  fill_background (w, reg);
  cairo_region_destroy (reg);
  draw_border (w);
  send_simple (w, SW_REFRESH, SW_MASK (SW_REFRESH));
  for (c = w->first; c != NULL; c = c->next)
    {
      expose_tree (c);
    }
}

/* Repaints what was under the rectangle r (top-level coordinates) of
   parent after a child left it.  */
static void expose_area (wt_win *parent, cairo_rectangle_int_t *r)
{
  cairo_region_t *reg;
  cairo_rectangle_int_t cr;
  wt_win *c;

  if (!viewable (parent))
    {
      return;
    }
  reg = visible_region (parent);
  subtract_children (reg, parent);
  cairo_region_intersect_rectangle (reg, r);
  if (!cairo_region_is_empty (reg))
    {
      fill_background (parent, reg);
      send_simple (parent, SW_REFRESH, SW_MASK (SW_REFRESH));
    }
  cairo_region_destroy (reg);
  for (c = parent->first; c != NULL; c = c->next)
    {
      if (c->mapped && !c->destroyed)
	{
	  outer_rect (c, &cr);
	  if (cr.x < r->x + r->width && r->x < cr.x + cr.width
	      && cr.y < r->y + r->height && r->y < cr.y + cr.height)
	    {
	      expose_tree (c);
	    }
	}
    }
}

/* ------------------------------------------------------------------ */
/* Top-level windows                                                   */

static void realloc_surface (wt_win *t)
{
  int pw, ph;
  float scale = 1.0f;
  cairo_surface_t *ns;

  if (t->sdl != NULL)
    {
      scale = SDL_GetWindowPixelDensity (t->sdl);
      if (scale <= 0)
	{
	  scale = 1.0f;
	}
    }
  pw = (int) ceilf ((t->w + 2 * top_border (t)) * scale);
  ph = (int) ceilf ((t->h + 2 * top_border (t)) * scale);
  if (pw < 1)
    {
      pw = 1;
    }
  if (ph < 1)
    {
      ph = 1;
    }
  if (t->surf != NULL && pw == t->pw && ph == t->ph && scale == t->scale)
    {
      return;
    }
  ns = cairo_image_surface_create (CAIRO_FORMAT_RGB24, pw, ph);
  cairo_surface_set_device_scale (ns, scale, scale);
  {
    cairo_t *cr = cairo_create (ns);

    set_pixel_source (cr, t->bg_pixel);
    cairo_paint (cr);
    if (t->surf != NULL)
      {
	cairo_set_source_surface (cr, t->surf, 0, 0);
	cairo_paint (cr);
	cairo_surface_destroy (t->surf);
      }
    cairo_destroy (cr);
  }
  t->surf = ns;
  t->pw = pw;
  t->ph = ph;
  t->scale = scale;
  if (t->tex != NULL)
    {
      SDL_DestroyTexture (t->tex);
      t->tex = NULL;
    }
  t->dirty = 1;
}

static void create_sdl_window (wt_win *t)
{
  wt_win *parent = last_input_top;

  if (t->override_redirect && parent != NULL && parent->sdl != NULL)
    {
      t->sdl = SDL_CreatePopupWindow (parent->sdl, t->x - parent->x,
				      t->y - parent->y,
				      t->w + 2 * top_border (t),
				      t->h + 2 * top_border (t),
				      SDL_WINDOW_POPUP_MENU
				      | SDL_WINDOW_HIGH_PIXEL_DENSITY
				      | SDL_WINDOW_HIDDEN);
    }
  else
    {
      t->sdl = SDL_CreateWindow (t->title ? t->title : "", t->w, t->h,
				 SDL_WINDOW_RESIZABLE
				 | SDL_WINDOW_HIGH_PIXEL_DENSITY
				 | SDL_WINDOW_HIDDEN
				 | (t->override_redirect
				    ? SDL_WINDOW_BORDERLESS : 0));
    }
  if (t->sdl == NULL)
    {
      fprintf (stderr, "simwin: cannot create window: %s\n", SDL_GetError ());
      exit (1);
    }
  t->ren = SDL_CreateRenderer (t->sdl, NULL);
  SDL_SetPointerProperty (SDL_GetWindowProperties (t->sdl), "wt_win", t);
}

static wt_win *top_of_sdl (SDL_WindowID id)
{
  SDL_Window *sw = SDL_GetWindowFromID (id);

  if (sw == NULL)
    {
      return NULL;
    }
  return SDL_GetPointerProperty (SDL_GetWindowProperties (sw), "wt_win",
				 NULL);
}

static void present (wt_win *t)
{
  if (!t->dirty || t->sdl == NULL || t->surf == NULL || !t->mapped)
    {
      return;
    }
  if (t->tex == NULL)
    {
      t->tex = SDL_CreateTexture (t->ren, SDL_PIXELFORMAT_XRGB8888,
				  SDL_TEXTUREACCESS_STREAMING, t->pw, t->ph);
    }
  cairo_surface_flush (t->surf);
  SDL_UpdateTexture (t->tex, NULL, cairo_image_surface_get_data (t->surf),
		     cairo_image_surface_get_stride (t->surf));
  SDL_RenderClear (t->ren);
  SDL_RenderTexture (t->ren, t->tex, NULL, NULL);
  SDL_RenderPresent (t->ren);
  t->dirty = 0;
  if (getenv ("SIMWIN_DUMP") != NULL)
    {
      char path[512];

      snprintf (path, sizeof path, "%s%ld.png", getenv ("SIMWIN_DUMP"), t->id);
      cairo_surface_write_to_png (t->surf, path);
    }
}

static void present_all (void)
{
  wt_win *t;

  for (t = root_win.first; t != NULL; t = t->next)
    {
      present (t);
    }
}

/* ------------------------------------------------------------------ */
/* Pointer and keyboard delivery                                       */

static int contains (wt_win *w, float x, float y)
{
  int ax, ay;

  abs_origin (w, &ax, &ay);
  return x >= ax - w->bw && y >= ay - w->bw
    && x < ax + w->w + w->bw && y < ay + w->h + w->bw;
}

static wt_win *deepest_at (wt_win *w, float x, float y)
{
  wt_win *c;

  for (c = w->last; c != NULL; c = c->prev)
    {
      if (c->mapped && !c->destroyed && contains (c, x, y))
	{
	  return deepest_at (c, x, y);
	}
    }
  return w;
}

static void deliver (wt_win *w, int type, long mask, int propagate,
		     float x, float y, int button)
{
  wt_event e;
  int ax, ay;

  while (w != NULL && w != &root_win && !(w->event_mask & mask))
    {
      if (!propagate)
	{
	  return;
	}
      w = w->parent;
    }
  if (w == NULL || w == &root_win)
    {
      return;
    }
  abs_origin (w, &ax, &ay);
  memset (&e, 0, sizeof e);
  e.kind = type;
  e.window = w->id;
  e.x = (int) floorf (x) - ax;
  e.y = (int) floorf (y) - ay;
  e.detail = button;
  enqueue (&e);
  if (type == SW_BUTTON_DOWN && grab_win == NULL)
    {
      grab_win = w;
      grab_implicit = 1;
    }
}

static int is_ancestor (wt_win *a, wt_win *w)
{
  for (; w != NULL; w = w->parent)
    {
      if (w == a)
	{
	  return 1;
	}
    }
  return 0;
}

static void update_cursor (void)
{
  wt_win *w;
  long c = 0;

  for (w = pointer_win; w != NULL && w != &root_win; w = w->parent)
    {
      if (w->cursor)
	{
	  c = w->cursor;
	  break;
	}
    }
  if (c > 0 && c < 3 && cursors[c] != NULL)
    {
      SDL_SetCursor (cursors[c]);
    }
  else if (cursors[1] != NULL)
    {
      SDL_SetCursor (cursors[1]);
    }
}

/* Sends Leave and Enter events for the pointer moving from the deepest
   window a to b, as X does for crossings between nested windows.  */
static void crossing (wt_win *a, wt_win *b, float x, float y)
{
  wt_win *w, *chain[64];
  int n = 0, i;

  for (w = a; w != NULL && w != &root_win && !is_ancestor (w, b);
       w = w->parent)
    {
      deliver (w, SW_LEAVE, SW_MASK (SW_LEAVE), 0, x, y, 0);
    }
  for (w = b; w != NULL && w != &root_win && !is_ancestor (w, a) && n < 64;
       w = w->parent)
    {
      chain[n++] = w;
    }
  for (i = n - 1; i >= 0; i--)
    {
      deliver (chain[i], SW_ENTER, SW_MASK (SW_ENTER), 0, x, y, 0);
    }
}

static void pointer_moved (wt_win *top, float x, float y)
{
  wt_win *now = top != NULL ? deepest_at (top, x, y) : NULL;

  pointer_top = top;
  pointer_x = x;
  pointer_y = y;
  if (now != pointer_win)
    {
      if (grab_win == NULL)
	{
	  crossing (pointer_win, now, x, y);
	}
      pointer_win = now;
      update_cursor ();
    }
}

/* Coordinates of the pointer in the top-level of w.  */
static void pointer_in (wt_win *w, float *x, float *y)
{
  wt_win *t = top_of (w);

  *x = pointer_x + (pointer_top ? pointer_top->x : 0) - (t ? t->x : 0);
  *y = pointer_y + (pointer_top ? pointer_top->y : 0) - (t ? t->y : 0);
}

static void pointer_event (int type, long mask, int button)
{
  float x, y;

  if (grab_win != NULL)
    {
      if (grab_win->destroyed)
	{
	  grab_win = NULL;
	  return;
	}
      pointer_in (grab_win, &x, &y);
      if (grab_win->event_mask & mask)
	{
	  deliver (grab_win, type, mask, 0, x, y, button);
	}
      else if (type == SW_BUTTON_UP || type == SW_MOTION)
	{
	  deliver (pointer_win, type, mask, 1, pointer_x, pointer_y, button);
	}
      return;
    }
  if (pointer_win != NULL)
    {
      deliver (pointer_win, type, mask, 1, pointer_x, pointer_y, button);
    }
}

static long keysym_of (SDL_Keycode k, int *ch)
{
  static const struct { SDL_Keycode k; long sym; int ch; } map[] = {
    { SDLK_RETURN, 0xff0d, 13 }, { SDLK_KP_ENTER, 0xff8d, 13 },
    { SDLK_BACKSPACE, 0xff08, 8 }, { SDLK_TAB, 0xff09, 9 },
    { SDLK_ESCAPE, 0xff1b, 27 }, { SDLK_DELETE, 0xffff, 127 },
    { SDLK_LEFT, 0xff51, 0 }, { SDLK_UP, 0xff52, 0 },
    { SDLK_RIGHT, 0xff53, 0 }, { SDLK_DOWN, 0xff54, 0 },
    { SDLK_HOME, 0xff50, 0 }, { SDLK_END, 0xff57, 0 },
    { SDLK_PAGEUP, 0xff55, 0 }, { SDLK_PAGEDOWN, 0xff56, 0 },
    { SDLK_INSERT, 0xff63, 0 },
    { SDLK_F1, 0xffbe, 0 }, { SDLK_F2, 0xffbf, 0 }, { SDLK_F3, 0xffc0, 0 },
    { SDLK_F4, 0xffc1, 0 }, { SDLK_F5, 0xffc2, 0 }, { SDLK_F6, 0xffc3, 0 },
    { SDLK_F7, 0xffc4, 0 }, { SDLK_F8, 0xffc5, 0 }, { SDLK_F9, 0xffc6, 0 },
    { SDLK_F10, 0xffc7, 0 }, { SDLK_F11, 0xffc8, 0 }, { SDLK_F12, 0xffc9, 0 },
  };
  size_t i;

  for (i = 0; i < sizeof map / sizeof map[0]; i++)
    {
      if (map[i].k == k)
	{
	  *ch = map[i].ch;
	  return map[i].sym;
	}
    }
  if (k >= 32 && k < 256 && k != 127)
    {
      *ch = (int) k;
      return (long) k;
    }
  *ch = 0;
  return 0;
}

static void key_event (SDL_KeyboardEvent *ke)
{
  SDL_Keycode k = SDL_GetKeyFromScancode (ke->scancode, ke->mod, false);
  wt_win *t = top_of_sdl (ke->windowID), *target;
  wt_event e;
  int ch, ax, ay;
  long sym = keysym_of (k, &ch);

  if (sym == 0 || t == NULL)
    {
      return;
    }
  if ((ke->mod & SDL_KMOD_CTRL) && ch >= 64 && ch < 128)
    {
      ch &= 0x1f;
    }
  if (focus_win != NULL && viewable (focus_win) && top_of (focus_win) == t)
    {
      target = focus_win;
    }
  else
    {
      target = (pointer_top == t && pointer_win != NULL) ? pointer_win : t;
    }
  while (target != &root_win && !(target->event_mask & SW_MASK (SW_KEY)))
    {
      target = target->parent;
    }
  if (target == &root_win)
    {
      return;
    }
  abs_origin (target, &ax, &ay);
  memset (&e, 0, sizeof e);
  e.kind = SW_KEY;
  e.window = target->id;
  e.x = (int) pointer_x - ax;
  e.y = (int) pointer_y - ay;
  e.detail = sym;
  e.ch = ch;
  enqueue (&e);
}

static void top_resized (wt_win *t, int w, int h)
{
  if (w == t->w && h == t->h)
    {
      realloc_surface (t);
      return;
    }
  t->w = w;
  t->h = h;
  realloc_surface (t);
  send_simple (t, SW_RESIZE, SW_MASK (SW_RESIZE));
  expose_tree (t);
}

static void translate (SDL_Event *ev)
{
  wt_win *t;

  switch (ev->type)
    {
    case SDL_EVENT_MOUSE_MOTION:
      t = top_of_sdl (ev->motion.windowID);
      pointer_moved (t, ev->motion.x, ev->motion.y);
      pointer_event (SW_MOTION, SW_MASK (SW_MOTION), 0);
      break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
      t = top_of_sdl (ev->button.windowID);
      last_input_top = t != NULL && !t->override_redirect ? t
	: last_input_top;
      pointer_moved (t, ev->button.x, ev->button.y);
      if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN)
	{
	  buttons_down |= 1u << ev->button.button;
	  pointer_event (SW_BUTTON_DOWN, SW_MASK (SW_BUTTON_DOWN), ev->button.button);
	}
      else
	{
	  buttons_down &= ~(1u << ev->button.button);
	  pointer_event (SW_BUTTON_UP, SW_MASK (SW_BUTTON_UP), ev->button.button);
	  if (grab_implicit && buttons_down == 0)
	    {
	      grab_win = NULL;
	      grab_implicit = 0;
	      pointer_win = NULL;
	      pointer_moved (pointer_top, pointer_x, pointer_y);
	    }
	}
      break;
    case SDL_EVENT_MOUSE_WHEEL:
      {
	int b = ev->wheel.integer_y > 0 ? 4 : ev->wheel.integer_y < 0 ? 5 : 0;

	if (b)
	  {
	    pointer_event (SW_BUTTON_DOWN, SW_MASK (SW_BUTTON_DOWN), b);
	    pointer_event (SW_BUTTON_UP, SW_MASK (SW_BUTTON_UP), b);
	    if (grab_implicit)
	      {
		grab_win = NULL;
		grab_implicit = 0;
	      }
	  }
      }
      break;
    case SDL_EVENT_KEY_DOWN:
      key_event (&ev->key);
      break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
      t = top_of_sdl (ev->window.windowID);
      if (t == pointer_top && grab_win == NULL)
	{
	  pointer_moved (NULL, 0, 0);
	}
      break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
      t = top_of_sdl (ev->window.windowID);
      focus_top = t;
      if (t != NULL && !t->override_redirect)
	{
	  last_input_top = t;
	}
      break;
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
      t = top_of_sdl (ev->window.windowID);
      if (t != NULL)
	{
	  int w, h;

	  SDL_GetWindowSize (t->sdl, &w, &h);
	  top_resized (t, w - 2 * top_border (t), h - 2 * top_border (t));
	}
      break;
    case SDL_EVENT_WINDOW_EXPOSED:
      t = top_of_sdl (ev->window.windowID);
      if (t != NULL)
	{
	  t->dirty = 1;
	}
      break;
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
      t = top_of_sdl (ev->window.windowID);
      if (t != NULL && (t->event_mask & SW_MASK (SW_CLOSE)))
	{
	  send_simple (t, SW_CLOSE, SW_MASK (SW_CLOSE));
	  break;
	}
      exit (0);
    case SDL_EVENT_QUIT:
      exit (0);
    default:
      break;
    }
}

static void check_alarm (void)
{
  Uint64 now = SDL_GetTicks ();
  int i;

  for (i = 0; i < nalarms; i++)
    {
      if (now >= alarms[i].deadline)
	{
	  wt_event e;

	  memset (&e, 0, sizeof e);
	  e.kind = SW_ALARM;
	  e.window = alarms[i].window;
	  enqueue (&e);
	  alarms[i--] = alarms[--nalarms];
	}
    }
}

/* Milliseconds until the next alarm, or -1 for none.  */
static Sint32 next_alarm (void)
{
  Uint64 now = SDL_GetTicks ();
  Sint32 t = -1;
  int i;

  for (i = 0; i < nalarms; i++)
    {
      Sint32 left = alarms[i].deadline > now
	? (Sint32) (alarms[i].deadline - now) : 0;

      if (t < 0 || left < t)
	{
	  t = left;
	}
    }
  return t;
}

/* Test input: SIMWIN_SCRIPT names a file of commands run against the most
   recently used top-level window, injected as SDL events --
     wait MS | move X Y | click X Y [BUTTON] | down X Y [BUTTON] | up X Y [BUTTON]
     | type TEXT | key NAME | dump FILE | tree
   dump also writes other visible top-level windows to FILE-<id>.png.
   Coordinates are in the target window; down and up move there first.  */

static FILE *script;
static int script_started;
static Uint64 script_next;

static wt_win *script_target (void)
{
  wt_win *t;

  if (last_input_top != NULL && last_input_top->sdl != NULL)
    {
      return last_input_top;
    }
  for (t = root_win.first; t != NULL; t = t->next)
    {
      if (t->mapped && t->sdl != NULL)
	{
	  return t;
	}
    }
  return NULL;
}

static void push_mouse (wt_win *t, Uint32 type, float x, float y, int button)
{
  SDL_Event e;

  memset (&e, 0, sizeof e);
  e.type = type;
  if (type == SDL_EVENT_MOUSE_MOTION)
    {
      e.motion.windowID = SDL_GetWindowID (t->sdl);
      e.motion.x = x;
      e.motion.y = y;
    }
  else
    {
      e.button.windowID = SDL_GetWindowID (t->sdl);
      e.button.button = (Uint8) button;
      e.button.down = type == SDL_EVENT_MOUSE_BUTTON_DOWN;
      e.button.x = x;
      e.button.y = y;
    }
  SDL_PushEvent (&e);
}

static void push_key (wt_win *t, SDL_Keycode k)
{
  SDL_Event e;
  SDL_Keymod mod = 0;

  memset (&e, 0, sizeof e);
  e.type = SDL_EVENT_KEY_DOWN;
  e.key.windowID = SDL_GetWindowID (t->sdl);
  if (k >= 'A' && k <= 'Z')
    {
      k += 'a' - 'A';
      mod = SDL_KMOD_LSHIFT;
    }
  e.key.scancode = SDL_GetScancodeFromKey (k, mod ? NULL : &mod);
  e.key.key = k;
  e.key.mod = mod;
  e.key.down = true;
  SDL_PushEvent (&e);
}

static void print_tree (wt_win *w, int depth)
{
  wt_win *c;

  fprintf (stderr, "%*s%ld %dx%d+%d+%d bw=%d %s mask=%lx\n", depth * 2, "",
	   w->id, w->w, w->h, w->x, w->y, w->bw,
	   w->mapped ? "mapped" : "unmapped", w->event_mask);
  for (c = w->first; c != NULL; c = c->next)
    {
      print_tree (c, depth + 1);
    }
}

static void run_script (void)
{
  char line[512];
  wt_win *t;

  if (!script_started)
    {
      const char *path = getenv ("SIMWIN_SCRIPT");

      script_started = 1;
      if (path != NULL && (script = fopen (path, "r")) == NULL)
	{
	  fprintf (stderr, "simwin: cannot open %s\n", path);
	}
    }
  while (script != NULL && SDL_GetTicks () >= script_next
	 && (t = script_target ()) != NULL)
    {
      char cmd[32], arg[480];
      float x = 0, y = 0;
      int b = 1;

      if (fgets (line, sizeof line, script) == NULL)
	{
	  fclose (script);
	  script = NULL;
	  return;
	}
      line[strcspn (line, "\n")] = '\0';
      arg[0] = '\0';
      if (sscanf (line, "%31s %479[^\n]", cmd, arg) < 1)
	{
	  continue;
	}
      if (strcmp (cmd, "wait") == 0)
	{
	  script_next = SDL_GetTicks () + (Uint64) atol (arg);
	}
      else if (strcmp (cmd, "move") == 0
	       && sscanf (arg, "%f %f", &x, &y) == 2)
	{
	  push_mouse (t, SDL_EVENT_MOUSE_MOTION, x, y, 0);
	}
      else if (strcmp (cmd, "click") == 0
	       && sscanf (arg, "%f %f %d", &x, &y, &b) >= 2)
	{
	  push_mouse (t, SDL_EVENT_MOUSE_MOTION, x, y, 0);
	  push_mouse (t, SDL_EVENT_MOUSE_BUTTON_DOWN, x, y, b);
	  push_mouse (t, SDL_EVENT_MOUSE_BUTTON_UP, x, y, b);
	}
      else if ((strcmp (cmd, "down") == 0 || strcmp (cmd, "up") == 0)
	       && sscanf (arg, "%f %f %d", &x, &y, &b) >= 2)
	{
	  push_mouse (t, SDL_EVENT_MOUSE_MOTION, x, y, 0);
	  push_mouse (t, cmd[0] == 'd' ? SDL_EVENT_MOUSE_BUTTON_DOWN
		      : SDL_EVENT_MOUSE_BUTTON_UP, x, y, b);
	}
      else if (strcmp (cmd, "type") == 0)
	{
	  const char *c;

	  for (c = arg; *c; c++)
	    {
	      push_key (t, (SDL_Keycode) (unsigned char) *c);
	    }
	}
      else if (strcmp (cmd, "key") == 0)
	{
	  push_key (t, SDL_GetKeyFromName (arg));
	}
      else if (strcmp (cmd, "tree") == 0)
	{
	  print_tree (t, 0);
	}
      else if (strcmp (cmd, "dump") == 0)
	{
	  wt_win *o;

	  present_all ();
	  if (t->surf != NULL)
	    {
	      cairo_surface_write_to_png (t->surf, arg);
	    }
	  for (o = root_win.first; o != NULL; o = o->next)
	    {
	      if (o != t && o->mapped && o->surf != NULL)
		{
		  char path[600];

		  snprintf (path, sizeof path, "%s-%ld.png", arg, o->id);
		  cairo_surface_write_to_png (o->surf, path);
		}
	    }
	}
      else
	{
	  fprintf (stderr, "simwin: bad script line: %s\n", line);
	}
    }
}

static void pump (void)
{
  SDL_Event ev;

  run_script ();
  while (SDL_PollEvent (&ev))
    {
      translate (&ev);
    }
  check_alarm ();
}

/* ------------------------------------------------------------------ */
/* Drawing                                                             */

typedef void (*draw_fn) (cairo_t *cr, wt_gc *gc, void *arg);

static double line_width (wt_gc *gc)
{
  return gc->line_width > 0 ? gc->line_width : 1;
}

/* Offset for a stroke of the GC's width to cover whole pixels.  */
static double stroke_offset (wt_gc *gc)
{
  return ((int) line_width (gc) % 2) ? 0.5 : 0.0;
}

static cairo_pattern_t *stipple_pattern (wt_gc *gc, wt_pixmap *st)
{
  cairo_surface_t *s;
  cairo_pattern_t *pat;
  cairo_t *cr;

  s = cairo_image_surface_create (CAIRO_FORMAT_RGB24, st->w, st->h);
  cr = cairo_create (s);
  set_pixel_source (cr, gc->bg);
  cairo_paint (cr);
  set_pixel_source (cr, gc->fg);
  cairo_mask_surface (cr, st->surf, 0, 0);
  cairo_destroy (cr);
  pat = cairo_pattern_create_for_surface (s);
  cairo_surface_destroy (s);
  cairo_pattern_set_extend (pat, CAIRO_EXTEND_REPEAT);
  cairo_pattern_set_filter (pat, CAIRO_FILTER_NEAREST);
  return pat;
}

static void set_gc_source (cairo_t *cr, wt_gc *gc)
{
  wt_pixmap *st = gc->stippled ? pixmap_of (gc->stipple) : NULL;

  if (st != NULL && st->depth == 1)
    {
      cairo_pattern_t *pat = stipple_pattern (gc, st);

      cairo_set_source (cr, pat);
      cairo_pattern_destroy (pat);
    }
  else
    {
      set_pixel_source (cr, gc->fg);
    }
}

/* Resolves a drawable to a surface, its origin in that surface and the
   region drawing may touch (NULL for no clipping).  */
static cairo_surface_t *target_of (long d, wt_gc *gc, int *ox, int *oy,
				   cairo_region_t **clip, wt_win **win)
{
  wt_win *w = win_of (d);
  wt_pixmap *p;

  *clip = NULL;
  *win = NULL;
  *ox = *oy = 0;
  if (w != NULL && w != &root_win)
    {
      wt_win *t = top_of (w);

      if (!viewable (w) || t == NULL || t->surf == NULL)
	{
	  return NULL;
	}
      *win = w;
      abs_origin (w, ox, oy);
      *clip = visible_region (w);
      if (gc == NULL || !gc->include_inferiors)
	{
	  subtract_children (*clip, w);
	}
      return t->surf;
    }
  p = pixmap_of (d);
  return p != NULL ? p->surf : NULL;
}

static void xor_into (cairo_surface_t *dst, cairo_surface_t *mask,
		      unsigned long fg)
{
  int w = cairo_image_surface_get_width (dst);
  int h = cairo_image_surface_get_height (dst);
  int ds = cairo_image_surface_get_stride (dst);
  int ms = cairo_image_surface_get_stride (mask);
  unsigned char *dd, *md;
  int x, y;

  cairo_surface_flush (dst);
  cairo_surface_flush (mask);
  dd = cairo_image_surface_get_data (dst);
  md = cairo_image_surface_get_data (mask);
  for (y = 0; y < h; y++)
    {
      uint32_t *drow = (uint32_t *) (dd + y * ds);
      unsigned char *mrow = md + y * ms;

      for (x = 0; x < w; x++)
	{
	  if (mrow[x] >= 128)
	    {
	      drow[x] ^= (uint32_t) (fg & 0xffffff);
	    }
	}
    }
  cairo_surface_mark_dirty (dst);
}

/* An involution on the pixels under the mask: the grey ramp from black to
   white maps onto the ramp from black to the selection colour and back.
   Other colours are left alone.  */
static void select_into (cairo_surface_t *dst, cairo_surface_t *mask)
{
  int w = cairo_image_surface_get_width (dst);
  int h = cairo_image_surface_get_height (dst);
  int ds = cairo_image_surface_get_stride (dst);
  int ms = cairo_image_surface_get_stride (mask);
  int sr = (SELECTION_RGB >> 16) & 0xff, sg = (SELECTION_RGB >> 8) & 0xff;
  int sb = SELECTION_RGB & 0xff;
  unsigned char *dd, *md;
  int x, y;

  cairo_surface_flush (dst);
  cairo_surface_flush (mask);
  dd = cairo_image_surface_get_data (dst);
  md = cairo_image_surface_get_data (mask);
  for (y = 0; y < h; y++)
    {
      uint32_t *drow = (uint32_t *) (dd + y * ds);
      unsigned char *mrow = md + y * ms;

      for (x = 0; x < w; x++)
	{
	  int r, g, b;

	  if (mrow[x] < 128)
	    {
	      continue;
	    }
	  r = (drow[x] >> 16) & 0xff;
	  g = (drow[x] >> 8) & 0xff;
	  b = drow[x] & 0xff;
	  if (abs (r - g) <= 2 && abs (g - b) <= 2)
	    {
	      double t = b / 255.0;

	      drow[x] = ((uint32_t) (t * sr + 0.5) << 16)
		| ((uint32_t) (t * sg + 0.5) << 8) | (uint32_t) (t * sb + 0.5);
	    }
	  else if (abs (r * sb - b * sr) <= 3 * sb && abs (g * sb - b * sg) <= 3 * sb)
	    {
	      uint32_t v = (uint32_t) (b * 255.0 / sb + 0.5);

	      if (v > 255)
		{
		  v = 255;
		}
	      drow[x] = (v << 16) | (v << 8) | v;
	    }
	}
    }
  cairo_surface_mark_dirty (dst);
}

static void do_draw (long d, wt_gc *gc, draw_fn fn, void *arg)
{
  int ox, oy;
  cairo_region_t *clip;
  wt_win *win;
  cairo_surface_t *surf = target_of (d, gc, &ox, &oy, &clip, &win);
  cairo_surface_t *mask = NULL;
  wt_pixmap *cm;
  cairo_t *cr;

  if (surf == NULL)
    {
      if (clip != NULL)
	{
	  cairo_region_destroy (clip);
	}
      return;
    }
  if (gc->function != GXcopy
      && cairo_image_surface_get_format (surf) != CAIRO_FORMAT_A8)
    {
      double sx, sy;

      cairo_surface_get_device_scale (surf, &sx, &sy);
      mask = cairo_image_surface_create (CAIRO_FORMAT_A8,
					 cairo_image_surface_get_width (surf),
					 cairo_image_surface_get_height (surf));
      cairo_surface_set_device_scale (mask, sx, sy);
      cr = cairo_create (mask);
      cairo_set_antialias (cr, CAIRO_ANTIALIAS_NONE);
    }
  else
    {
      cr = cairo_create (surf);
    }
  if (clip != NULL)
    {
      clip_to_region (cr, clip);
      cairo_region_destroy (clip);
    }
  cairo_translate (cr, ox, oy);
  cm = pixmap_of (gc->clip_mask);
  if (cm != NULL)
    {
      cairo_push_group (cr);
    }
  if (mask != NULL)
    {
      cairo_set_source_rgb (cr, 0, 0, 0);
    }
  else
    {
      set_gc_source (cr, gc);
    }
  cairo_set_line_width (cr, line_width (gc));
  fn (cr, gc, arg);
  if (cm != NULL)
    {
      cairo_pop_group_to_source (cr);
      cairo_mask_surface (cr, cm->surf, gc->clip_x, gc->clip_y);
    }
  cairo_destroy (cr);
  if (mask != NULL)
    {
      if (gc->invert)
	{
	  select_into (surf, mask);
	}
      else
	{
	  xor_into (surf, mask, gc->fg);
	}
      cairo_surface_destroy (mask);
    }
  if (win != NULL)
    {
      mark_dirty (win);
    }
}

typedef struct
  {
    double a[8];
    long *xs, *ys;
    long n;
    const char *s;
    long len;
  }
draw_args;

static void fn_point (cairo_t *cr, wt_gc *gc, void *arg)
{
  cairo_set_antialias (cr, CAIRO_ANTIALIAS_NONE);
  draw_args *a = arg;

  cairo_rectangle (cr, a->a[0], a->a[1], 1, 1);
  cairo_fill (cr);
}

static void fn_line (cairo_t *cr, wt_gc *gc, void *arg)
{
  cairo_set_antialias (cr, CAIRO_ANTIALIAS_NONE);
  draw_args *a = arg;
  double o = stroke_offset (gc);

  cairo_set_line_cap (cr, CAIRO_LINE_CAP_SQUARE);
  cairo_move_to (cr, a->a[0] + o, a->a[1] + o);
  cairo_line_to (cr, a->a[2] + o, a->a[3] + o);
  cairo_stroke (cr);
}

static void fn_rect (cairo_t *cr, wt_gc *gc, void *arg)
{
  cairo_set_antialias (cr, CAIRO_ANTIALIAS_NONE);
  draw_args *a = arg;
  double o = stroke_offset (gc);

  cairo_rectangle (cr, a->a[0] + o, a->a[1] + o, a->a[2], a->a[3]);
  cairo_stroke (cr);
}

static void fn_fill_rect (cairo_t *cr, wt_gc *gc, void *arg)
{
  cairo_set_antialias (cr, CAIRO_ANTIALIAS_NONE);
  draw_args *a = arg;

  cairo_rectangle (cr, a->a[0], a->a[1], a->a[2], a->a[3]);
  cairo_fill (cr);
}

/* X angles are 64ths of a degree, counter-clockwise from three o'clock.  */
static void arc_path (cairo_t *cr, double x, double y, double w, double h,
		      double a1, double a2, int pie)
{
  double start = -a1 / 64.0 * M_PI / 180.0;
  double end = -(a1 + a2) / 64.0 * M_PI / 180.0;

  if (w <= 0 || h <= 0)
    {
      return;
    }
  cairo_save (cr);
  cairo_translate (cr, x + w / 2.0, y + h / 2.0);
  cairo_scale (cr, w / 2.0, h / 2.0);
  if (pie)
    {
      cairo_move_to (cr, 0, 0);
    }
  if (a2 >= 0)
    {
      cairo_arc_negative (cr, 0, 0, 1, start, end);
    }
  else
    {
      cairo_arc (cr, 0, 0, 1, start, end);
    }
  if (pie)
    {
      cairo_close_path (cr);
    }
  cairo_restore (cr);
}

static void fn_arc (cairo_t *cr, wt_gc *gc, void *arg)
{
  draw_args *a = arg;
  double o = stroke_offset (gc);

  arc_path (cr, a->a[0] + o, a->a[1] + o, a->a[2], a->a[3], a->a[4],
	    a->a[5], 0);
  cairo_stroke (cr);
}

static void fn_fill_arc (cairo_t *cr, wt_gc *gc, void *arg)
{
  draw_args *a = arg;

  arc_path (cr, a->a[0], a->a[1], a->a[2], a->a[3], a->a[4], a->a[5],
	    fabs (a->a[5]) < 360 * 64);
  cairo_fill (cr);
}

static void fn_polygon (cairo_t *cr, wt_gc *gc, void *arg)
{
  draw_args *a = arg;
  long i;
  double x = 0, y = 0;

  for (i = 0; i < a->n; i++)
    {
      if (a->a[0] <= 0 && i > 0)
	{
	  x += a->xs[i];
	  y += a->ys[i];
	}
      else
	{
	  x = a->xs[i];
	  y = a->ys[i];
	}
      if (i == 0)
	{
	  cairo_move_to (cr, x, y);
	}
      else
	{
	  cairo_line_to (cr, x, y);
	}
    }
  cairo_close_path (cr);
  cairo_set_fill_rule (cr, CAIRO_FILL_RULE_EVEN_ODD);
  cairo_fill (cr);
}

/* ------------------------------------------------------------------ */
/* Fonts                                                               */

static char *latin1_to_utf8 (const char *s, long len)
{
  char *r = malloc (2 * len + 1), *p = r;
  long i;

  for (i = 0; i < len; i++)
    {
      unsigned char c = (unsigned char) s[i];

      if (c < 0x80)
	{
	  *p++ = (char) c;
	}
      else
	{
	  *p++ = (char) (0xc0 | (c >> 6));
	  *p++ = (char) (0x80 | (c & 0x3f));
	}
    }
  *p = '\0';
  return r;
}

static PangoLayout *make_layout (wt_font *f, const char *s, long len)
{
  PangoLayout *lay = pango_layout_new (pango_ctx);
  PangoAttrList *attrs = pango_attr_list_new ();
  char *u = latin1_to_utf8 (s, len);

  pango_attr_list_insert (attrs,
			  pango_attr_font_features_new ("kern 0, liga 0"));
  pango_layout_set_attributes (lay, attrs);
  pango_attr_list_unref (attrs);
  pango_layout_set_font_description (lay, f->desc);
  pango_layout_set_text (lay, u, -1);
  free (u);
  return lay;
}

static const char *family_for (const char *xfamily)
{
  static const struct { const char *x, *pango; } map[] = {
    { "helvetica", "Helvetica, Nimbus Sans, Liberation Sans, sans-serif" },
    { "times", "Times, Nimbus Roman, Liberation Serif, serif" },
    { "courier", "Courier, Nimbus Mono PS, Liberation Mono, monospace" },
    { "fixed", "monospace" },
    { "new century schoolbook", "C059, serif" },
    { "charter", "Charter, serif" },
    { "lucidatypewriter", "monospace" },
    { "lucidasanstypewriter", "monospace" },
    { "symbol", "Symbol, Standard Symbols PS" },
    { "sans", "sans-serif" },
    { "serif", "serif" },
    { "monospace", "monospace" },
  };
  size_t i;

  for (i = 0; i < sizeof map / sizeof map[0]; i++)
    {
      if (strcasecmp (xfamily, map[i].x) == 0)
	{
	  return map[i].pango;
	}
    }
  return "sans-serif";
}

/* Interprets an XLFD name, or one of the common aliases, as a Pango font
   description of a given pixel size.  */
static PangoFontDescription *parse_font_name (const char *name)
{
  PangoFontDescription *d = pango_font_description_new ();
  char buf[256], *f[16];
  int n = 0, px = 13, w, h;
  char *p;

  pango_font_description_set_family (d, "sans-serif");
  if (strcasecmp (name, "fixed") == 0)
    {
      pango_font_description_set_family (d, "monospace");
    }
  else if (sscanf (name, "%dx%d", &w, &h) == 2)
    {
      pango_font_description_set_family (d, "monospace");
      px = h;
    }
  else if (name[0] == '-' || name[0] == '*')
    {
      strncpy (buf, name, sizeof buf - 1);
      buf[sizeof buf - 1] = '\0';
      p = buf + (buf[0] == '-' ? 1 : 0);
      f[n++] = p;
      for (; *p && n < 16; p++)
	{
	  if (*p == '-')
	    {
	      *p = '\0';
	      f[n++] = p + 1;
	    }
	}
      if (n >= 14)
	{
	  int pixel = atoi (f[6]), point = atoi (f[7]), res = atoi (f[8]);

	  if (strcmp (f[1], "*") != 0)
	    {
	      pango_font_description_set_family (d, family_for (f[1]));
	    }
	  if (strcasecmp (f[2], "bold") == 0
	      || strcasecmp (f[2], "demibold") == 0)
	    {
	      pango_font_description_set_weight (d, PANGO_WEIGHT_BOLD);
	    }
	  if (strcasecmp (f[3], "i") == 0)
	    {
	      pango_font_description_set_style (d, PANGO_STYLE_ITALIC);
	    }
	  else if (strcasecmp (f[3], "o") == 0)
	    {
	      pango_font_description_set_style (d, PANGO_STYLE_OBLIQUE);
	    }
	  if (pixel > 0)
	    {
	      px = pixel;
	    }
	  else if (point > 0)
	    {
	      px = (int) (point / 10.0 * (res > 0 ? res : 75) / 72.0 + 0.5);
	    }
	}
    }
  else
    {
      pango_font_description_set_family (d, family_for (name));
    }
  pango_font_description_set_absolute_size (d, px * PANGO_SCALE);
  return d;
}

/* ------------------------------------------------------------------ */
/* Colours                                                             */

static long lookup_rgb_txt (const char *name)
{
  static char **names;
  static long *values;
  static int count = -1;
  char line[256];
  int i;

  if (count < 0)
    {
      FILE *f = fopen ("/usr/share/X11/rgb.txt", "r");
      int cap = 0;

      count = 0;
      while (f != NULL && fgets (line, sizeof line, f) != NULL)
	{
	  int r, g, b, off;
	  char *nm, *e;

	  if (line[0] == '!' || sscanf (line, "%d %d %d %n", &r, &g, &b, &off) < 3)
	    {
	      continue;
	    }
	  nm = line + off;
	  e = nm + strlen (nm);
	  while (e > nm && isspace ((unsigned char) e[-1]))
	    {
	      *--e = '\0';
	    }
	  if (count == cap)
	    {
	      cap = cap ? cap * 2 : 1024;
	      names = realloc (names, cap * sizeof *names);
	      values = realloc (values, cap * sizeof *values);
	    }
	  names[count] = strdup (nm);
	  values[count] = (r << 16) | (g << 8) | b;
	  count++;
	}
      if (f != NULL)
	{
	  fclose (f);
	}
    }
  for (i = 0; i < count; i++)
    {
      const char *a = names[i], *b = name;

      while (*a && *b)
	{
	  if (*a == ' ')
	    {
	      a++;
	      continue;
	    }
	  if (*b == ' ')
	    {
	      b++;
	      continue;
	    }
	  if (tolower ((unsigned char) *a) != tolower ((unsigned char) *b))
	    {
	      break;
	    }
	  a++;
	  b++;
	}
      if (*a == '\0' && *b == '\0')
	{
	  return values[i];
	}
    }
  return -1;
}

static long parse_color (const char *spec)
{
  size_t n;
  unsigned long v;

  while (*spec == ' ')
    {
      spec++;
    }
  n = strlen (spec);
  while (n > 0 && (spec[n - 1] == ' ' || spec[n - 1] == '\0'))
    {
      n--;
    }
  if (spec[0] == '#' && (n == 7 || n == 4))
    {
      v = strtoul (spec + 1, NULL, 16);
      if (n == 4)
	{
	  v = ((v & 0xf00) << 12) | ((v & 0xf00) << 8) | ((v & 0xf0) << 8)
	    | ((v & 0xf0) << 4) | ((v & 0xf) << 4) | (v & 0xf);
	}
      return (long) v;
    }
  {
    char buf[128];

    if (n >= sizeof buf)
      {
	return -1;
      }
    memcpy (buf, spec, n);
    buf[n] = '\0';
    return lookup_rgb_txt (buf);
  }
}

/* ------------------------------------------------------------------ */
/* Copying, shapes and fonts                                           */

typedef struct
  {
    cairo_surface_t *src;
    double sx, sy, w, h, dx, dy;
    int plane;
  }
copy_args;

static wt_font *font_of_gc (wt_gc *gc)
{
  if (gc->font > 0 && gc->font <= nfonts)
    {
      return fonts[gc->font - 1];
    }
  return NULL;
}

static void fn_text (cairo_t *cr, wt_gc *gc, void *arg)
{
  draw_args *a = arg;
  wt_font *f = font_of_gc (gc);
  PangoLayout *lay;
  int baseline;

  if (f == NULL)
    {
      return;
    }
  lay = make_layout (f, a->s, a->len);
  baseline = pango_layout_get_baseline (lay) / PANGO_SCALE;
  if (a->a[2] != 0)
    {
      int w = 0;
      long i;

      for (i = 0; i < a->len; i++)
	{
	  w += f->width[(unsigned char) a->s[i]];
	}
      cairo_save (cr);
      if (gc->function == GXcopy)
	{
	  set_pixel_source (cr, gc->bg);
	}
      cairo_rectangle (cr, a->a[0], a->a[1] - f->ascent, w,
		       f->ascent + f->descent);
      cairo_fill (cr);
      cairo_restore (cr);
    }
  cairo_move_to (cr, a->a[0], a->a[1] - baseline);
  pango_cairo_show_layout (cr, lay);
  g_object_unref (lay);
}

static void fn_copy (cairo_t *cr, wt_gc *gc, void *arg)
{
  copy_args *c = arg;

  cairo_rectangle (cr, c->dx, c->dy, c->w, c->h);
  cairo_clip (cr);
  if (c->plane)
    {
      if (gc->function == GXcopy)
	{
	  cairo_save (cr);
	  set_pixel_source (cr, gc->bg);
	  cairo_paint (cr);
	  cairo_restore (cr);
	}
      cairo_mask_surface (cr, c->src, c->dx - c->sx, c->dy - c->sy);
    }
  else
    {
      cairo_set_source_surface (cr, c->src, c->dx - c->sx, c->dy - c->sy);
      cairo_paint (cr);
    }
}

static cairo_surface_t *snapshot (long src, int sx, int sy, int w, int h,
				  int *plane)
{
  wt_win *sw = win_of (src);
  wt_pixmap *sp = pixmap_of (src);
  cairo_surface_t *s;
  cairo_t *cr;

  *plane = 0;
  if (sp != NULL)
    {
      *plane = sp->depth == 1;
      s = cairo_image_surface_create (*plane ? CAIRO_FORMAT_A8
				      : CAIRO_FORMAT_ARGB32, sx + w, sy + h);
      cr = cairo_create (s);
      cairo_set_source_surface (cr, sp->surf, 0, 0);
      cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
      cairo_paint (cr);
      cairo_destroy (cr);
      return s;
    }
  if (sw != NULL && sw != &root_win && viewable (sw))
    {
      wt_win *t = top_of (sw);
      int ax, ay;
      double scale = t->scale;

      abs_origin (sw, &ax, &ay);
      s = cairo_image_surface_create (CAIRO_FORMAT_RGB24,
				      (int) ceil ((sx + w) * scale),
				      (int) ceil ((sy + h) * scale));
      cairo_surface_set_device_scale (s, scale, scale);
      cr = cairo_create (s);
      cairo_set_source_surface (cr, t->surf, -ax, -ay);
      cairo_paint (cr);
      cairo_destroy (cr);
      return s;
    }
  return NULL;
}

static void round_rect_path (cairo_t *cr, double x, double y, double w,
			     double h, double r)
{
  if (r > w / 2)
    {
      r = w / 2;
    }
  if (r > h / 2)
    {
      r = h / 2;
    }
  cairo_new_sub_path (cr);
  cairo_arc (cr, x + w - r, y + r, r, -M_PI / 2, 0);
  cairo_arc (cr, x + w - r, y + h - r, r, 0, M_PI / 2);
  cairo_arc (cr, x + r, y + h - r, r, M_PI / 2, M_PI);
  cairo_arc (cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
  cairo_close_path (cr);
}

static void fn_round_rect (cairo_t *cr, wt_gc *gc, void *arg)
{
  draw_args *a = arg;

  if (a->a[5] != 0)
    {
      round_rect_path (cr, a->a[0], a->a[1], a->a[2], a->a[3], a->a[4]);
      cairo_fill (cr);
    }
  else
    {
      double lw = line_width (gc);

      round_rect_path (cr, a->a[0] + lw / 2, a->a[1] + lw / 2,
		       a->a[2] - lw, a->a[3] - lw, a->a[4] - lw / 2);
      cairo_stroke (cr);
    }
}

static void fn_aa_line (cairo_t *cr, wt_gc *gc, void *arg)
{
  draw_args *a = arg;

  cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);
  cairo_move_to (cr, a->a[0], a->a[1]);
  cairo_line_to (cr, a->a[2], a->a[3]);
  cairo_stroke (cr);
}

static long create_window (long parent_id, char *name, int override)
{
  wt_win *parent = win_of (parent_id), *w;

  if (parent == NULL)
    {
      parent = &root_win;
    }
  w = calloc (1, sizeof *w);
  w->parent = parent;
  w->w = w->h = 1;
  w->bw = 1;
  w->border_pixel = 0x000000;
  w->bg_pixel = 0xffffff;
  w->override_redirect = override;
  w->title = name != NULL ? latin1_to_utf8 (name, strlen (name)) : NULL;
  w->prev = parent->last;
  if (parent->last != NULL)
    {
      parent->last->next = w;
    }
  else
    {
      parent->first = w;
    }
  parent->last = w;
  w->id = new_id (OBJ_WIN, w);
  return w->id;
}

static void destroy_tree (wt_win *w)
{
  wt_win *c;

  for (c = w->first; c != NULL; c = c->next)
    {
      destroy_tree (c);
    }
  w->destroyed = 1;
  if (w->handler != NULL)
    {
      cim_callback_free (w->handler);
      w->handler = NULL;
    }
  if (grab_win == w)
    {
      grab_win = NULL;
    }
  if (pointer_win == w)
    {
      pointer_win = NULL;
    }
  if (pointer_top == w)
    {
      pointer_top = NULL;
    }
  if (focus_win == w)
    {
      focus_win = NULL;
    }
  if (last_input_top == w)
    {
      last_input_top = NULL;
    }
}

static void reconfigure (wt_win *w, int x, int y, int width, int height)
{
  cairo_rectangle_int_t old;
  int was_viewable = viewable (w);

  if (width < 1)
    {
      width = 1;
    }
  if (height < 1)
    {
      height = 1;
    }
  if (x == w->x && y == w->y && width == w->w && height == w->h)
    {
      return;
    }
  if (is_top (w))
    {
      int resized = width != w->w || height != w->h;

      w->x = x;
      w->y = y;
      w->w = width;
      w->h = height;
      if (w->sdl != NULL)
	{
	  if (w->override_redirect && last_input_top != NULL)
	    {
	      SDL_SetWindowPosition (w->sdl, x - last_input_top->x,
				     y - last_input_top->y);
	    }
	  else
	    {
	      SDL_SetWindowPosition (w->sdl, x, y);
	    }
	  if (resized)
	    {
	      SDL_SetWindowSize (w->sdl, width + 2 * top_border (w),
				 height + 2 * top_border (w));
	    }
	}
      send_simple (w, SW_RESIZE, SW_MASK (SW_RESIZE));
      if (resized && w->mapped)
	{
	  realloc_surface (w);
	  expose_tree (w);
	}
      return;
    }
  outer_rect (w, &old);
  w->x = x;
  w->y = y;
  w->w = width;
  w->h = height;
  send_simple (w, SW_RESIZE, SW_MASK (SW_RESIZE));
  if (was_viewable)
    {
      expose_area (w->parent, &old);
      expose_tree (w);
    }
}

static wt_font *load_font (PangoFontDescription *desc)
{
  wt_font *f = calloc (1, sizeof *f);
  PangoFontMetrics *m;
  int c;

  f->desc = desc;
  m = pango_context_get_metrics (pango_ctx, f->desc, NULL);
  f->ascent = (pango_font_metrics_get_ascent (m) + PANGO_SCALE - 1)
    / PANGO_SCALE;
  f->descent = (pango_font_metrics_get_descent (m) + PANGO_SCALE - 1)
    / PANGO_SCALE;
  pango_font_metrics_unref (m);
  f->minw = 1 << 30;
  for (c = 32; c < 256; c++)
    {
      char ch = (char) c;
      PangoLayout *lay;
      int w;

      if (c >= 127 && c < 160)
	{
	  continue;
	}
      lay = make_layout (f, &ch, 1);
      pango_layout_get_pixel_size (lay, &w, NULL);
      g_object_unref (lay);
      f->width[c] = w;
      if (w > f->maxw)
	{
	  f->maxw = w;
	}
      if (w > 0 && w < f->minw)
	{
	  f->minw = w;
	}
    }
  fonts = realloc (fonts, (nfonts + 1) * sizeof *fonts);
  fonts[nfonts++] = f;
  f->fid = nfonts;
  return f;
}

/* ==================================================================== */
/* The interface used by the windowtools module                        */

static int opened;

void sw_open (void)
{
  cairo_font_options_t *fo;

  if (opened)
    {
      return;
    }
  opened = 1;
  if (!SDL_Init (SDL_INIT_VIDEO))
    {
      fprintf (stderr, "simwin: %s\n", SDL_GetError ());
      exit (1);
    }
  root_win.id = ROOT_ID;
  root_win.mapped = 1;
  root_win.bg_pixel = 0xffffff;
  pango_ctx = pango_font_map_create_context (pango_cairo_font_map_get_default ());
  fo = cairo_font_options_create ();
  cairo_font_options_set_antialias (fo, CAIRO_ANTIALIAS_GRAY);
  cairo_font_options_set_hint_metrics (fo, CAIRO_HINT_METRICS_ON);
  cairo_font_options_set_hint_style (fo, CAIRO_HINT_STYLE_SLIGHT);
  pango_cairo_context_set_font_options (pango_ctx, fo);
  cairo_font_options_destroy (fo);
  cursors[1] = SDL_CreateSystemCursor (SDL_SYSTEM_CURSOR_DEFAULT);
  cursors[2] = SDL_CreateSystemCursor (SDL_SYSTEM_CURSOR_TEXT);
}

/* A NUL-terminated copy of a Simula text.  */
static char *c_string (const char *t, long len)
{
  char *r = malloc (len + 1);

  if (len > 0 && t != NULL)
    {
      memcpy (r, t, len);
    }
  r[len > 0 ? len : 0] = '\0';
  return r;
}

/* Windows ---------------------------------------------------------------- */

/* A new window, top-level if parent is 0, whose events go to handler.
   It starts hidden, receiving refresh, resize and alarm events.  */
long sw_window (long parent, char *title, long tlen, cim_proc handler)
{
  char *t;
  long id;
  wt_win *w;

  sw_open ();
  t = c_string (title, tlen);
  id = create_window (parent > 0 ? parent : ROOT_ID, t, 0);
  free (t);
  w = win_of (id);
  w->handler = cim_callback_new (handler);
  w->event_mask = SW_MASK (SW_REFRESH) | SW_MASK (SW_RESIZE)
    | SW_MASK (SW_ALARM);
  return id;
}

void sw_set_title (long id, char *title, long tlen)
{
  wt_win *w = win_of (id);
  char *t;

  if (w == NULL || w == &root_win)
    {
      return;
    }
  t = c_string (title, tlen);
  free (w->title);
  w->title = latin1_to_utf8 (t, (long) strlen (t));
  free (t);
  if (w->sdl != NULL)
    {
      SDL_SetWindowTitle (w->sdl, w->title);
    }
}

void sw_geometry (long id, long x, long y, long width, long height)
{
  wt_win *w = win_of (id);

  if (w != NULL && w != &root_win && !w->destroyed)
    {
      reconfigure (w, (int) x, (int) y, (int) width, (int) height);
    }
}

void sw_show (long id)
{
  wt_win *w = win_of (id);

  if (w == NULL || w == &root_win || w->mapped || w->destroyed)
    {
      return;
    }
  w->mapped = 1;
  if (is_top (w))
    {
      if (w->sdl == NULL)
	{
	  create_sdl_window (w);
	}
      SDL_SetWindowSize (w->sdl, w->w + 2 * top_border (w),
			 w->h + 2 * top_border (w));
      SDL_ShowWindow (w->sdl);
      if (!w->override_redirect)
	{
	  last_input_top = w;
	}
      realloc_surface (w);
    }
  expose_tree (w);
}

void sw_hide (long id)
{
  wt_win *w = win_of (id);
  cairo_rectangle_int_t r;
  int was_viewable = viewable (w);

  if (w == NULL || w == &root_win || !w->mapped)
    {
      return;
    }
  if (!is_top (w))
    {
      outer_rect (w, &r);
    }
  w->mapped = 0;
  if (is_top (w))
    {
      if (w->sdl != NULL)
	{
	  SDL_HideWindow (w->sdl);
	}
    }
  else if (was_viewable)
    {
      expose_area (w->parent, &r);
    }
  if (pointer_win != NULL && is_ancestor (w, pointer_win))
    {
      pointer_win = w->parent != &root_win ? w->parent : NULL;
    }
  if (focus_win != NULL && is_ancestor (w, focus_win))
    {
      focus_win = NULL;
    }
}

void sw_raise (long id)
{
  wt_win *w = win_of (id), *p;

  if (w == NULL || w == &root_win)
    {
      return;
    }
  if (is_top (w))
    {
      if (w->sdl != NULL)
	{
	  SDL_RaiseWindow (w->sdl);
	}
      return;
    }
  p = w->parent;
  if (p->last == w)
    {
      return;
    }
  if (w->prev != NULL)
    {
      w->prev->next = w->next;
    }
  else
    {
      p->first = w->next;
    }
  w->next->prev = w->prev;
  w->prev = p->last;
  w->next = NULL;
  p->last->next = w;
  p->last = w;
  expose_tree (w);
}

void sw_destroy (long id)
{
  wt_win *w = win_of (id);
  cairo_rectangle_int_t r;
  int was_viewable;

  if (w == NULL || w == &root_win || w->destroyed)
    {
      return;
    }
  was_viewable = viewable (w);
  if (!is_top (w))
    {
      outer_rect (w, &r);
    }
  destroy_tree (w);
  if (w->prev != NULL)
    {
      w->prev->next = w->next;
    }
  else
    {
      w->parent->first = w->next;
    }
  if (w->next != NULL)
    {
      w->next->prev = w->prev;
    }
  else
    {
      w->parent->last = w->prev;
    }
  w->next = w->prev = NULL;
  if (is_top (w))
    {
      if (w->tex != NULL)
	{
	  SDL_DestroyTexture (w->tex);
	}
      if (w->ren != NULL)
	{
	  SDL_DestroyRenderer (w->ren);
	}
      if (w->sdl != NULL)
	{
	  SDL_DestroyWindow (w->sdl);
	}
      if (w->surf != NULL)
	{
	  cairo_surface_destroy (w->surf);
	}
      w->sdl = NULL;
      w->ren = NULL;
      w->tex = NULL;
      w->surf = NULL;
    }
  else if (was_viewable)
    {
      expose_area (w->parent, &r);
    }
}

void sw_background (long id, long rgb)
{
  wt_win *w = win_of (id);

  if (w != NULL)
    {
      w->bg_pixel = (unsigned long) rgb;
      w->bg_pixmap = 0;
    }
}

void sw_border (long id, long width, long rgb)
{
  wt_win *w = win_of (id);
  cairo_rectangle_int_t old;

  if (w == NULL || w == &root_win)
    {
      return;
    }
  w->border_pixel = (unsigned long) rgb;
  if (width == w->bw)
    {
      if (viewable (w))
	{
	  draw_border (w);
	}
      return;
    }
  if (viewable (w) && !is_top (w))
    {
      outer_rect (w, &old);
      w->bw = (int) width;
      expose_area (w->parent, &old);
      expose_tree (w);
    }
  else
    {
      w->bw = (int) width;
    }
}

/* The events, as a mask of 1 << kind, the window wants.  */
void sw_select (long id, long mask)
{
  wt_win *w = win_of (id);

  if (w != NULL)
    {
      w->event_mask = mask;
    }
}

/* Fills an area, or with width or height 0 the whole window, with the
   window's background.  */
void sw_clear (long id, long x, long y, long width, long height)
{
  wt_win *w = win_of (id);
  cairo_region_t *reg;
  cairo_rectangle_int_t r;
  int ax, ay;

  if (!viewable (w))
    {
      return;
    }
  reg = visible_region (w);
  subtract_children (reg, w);
  if (width > 0 && height > 0)
    {
      abs_origin (w, &ax, &ay);
      r.x = ax + (int) x;
      r.y = ay + (int) y;
      r.width = (int) width;
      r.height = (int) height;
      cairo_region_intersect_rectangle (reg, &r);
    }
  fill_background (w, reg);
  cairo_region_destroy (reg);
}

void sw_cursor (long id, long kind)
{
  wt_win *w = win_of (id);

  if (w != NULL)
    {
      w->cursor = kind;
      update_cursor ();
    }
}

/* Gives the window the keyboard focus of its top-level window; 0 removes
   the focus, so keys go to the window under the pointer again.  */
void sw_focus (long id)
{
  wt_win *w = win_of (id);

  focus_win = w != NULL && w != &root_win ? w : NULL;
}

long sw_focused (void)
{
  return focus_win != NULL ? focus_win->id : 0;
}

/* An alarm event for the window after ms milliseconds, replacing any it
   has; ms <= 0 cancels it.  */
void sw_alarm (long id, long ms)
{
  int i;

  for (i = 0; i < nalarms; i++)
    {
      if (alarms[i].window == id)
	{
	  alarms[i--] = alarms[--nalarms];
	}
    }
  if (ms > 0 && nalarms < MAX_ALARMS)
    {
      alarms[nalarms].window = id;
      alarms[nalarms].deadline = SDL_GetTicks () + (Uint64) ms;
      nalarms++;
    }
}

/* Drawing ----------------------------------------------------------------- */

/* Colours are 0xRRGGBB.  mode is SW_DRAW, SW_XOR (rgb is xor-ed into the
   pixels) or SW_SELECT (white and the selection colour are swapped).  */
static void init_gc (wt_gc *gc, long rgb, long lw, long mode)
{
  memset (gc, 0, sizeof *gc);
  gc->fg = (unsigned long) rgb & 0xffffff;
  gc->bg = 0xffffff;
  gc->line_width = (int) lw;
  gc->function = mode == SW_DRAW ? GXcopy : GXxor;
  gc->invert = mode == SW_SELECT;
}

void sw_point (long id, long x, long y, long rgb, long mode)
{
  wt_gc gc;
  draw_args a;

  init_gc (&gc, rgb, 1, mode);
  a.a[0] = x;
  a.a[1] = y;
  do_draw (id, &gc, fn_point, &a);
}

void sw_line (long id, long x1, long y1, long x2, long y2, long rgb, long lw,
	      long mode)
{
  wt_gc gc;
  draw_args a;

  init_gc (&gc, rgb, lw, mode);
  a.a[0] = x1;
  a.a[1] = y1;
  a.a[2] = x2;
  a.a[3] = y2;
  do_draw (id, &gc, fn_line, &a);
}

/* An antialiased line with round ends.  */
void sw_smooth_line (long id, long x1, long y1, long x2, long y2, long rgb,
		     long lw, long mode)
{
  wt_gc gc;
  draw_args a;

  init_gc (&gc, rgb, lw, mode);
  a.a[0] = x1 + 0.5;
  a.a[1] = y1 + 0.5;
  a.a[2] = x2 + 0.5;
  a.a[3] = y2 + 0.5;
  do_draw (id, &gc, fn_aa_line, &a);
}

void sw_rect (long id, long x, long y, long w, long h, long rgb, long lw,
	      long filled, long mode)
{
  wt_gc gc;
  draw_args a;

  init_gc (&gc, rgb, lw, mode);
  a.a[0] = x;
  a.a[1] = y;
  a.a[2] = w;
  a.a[3] = h;
  do_draw (id, &gc, filled ? fn_fill_rect : fn_rect, &a);
}

/* A rectangle with corners of radius r, filling or outlined just inside
   the area.  */
void sw_round_rect (long id, long x, long y, long w, long h, long r,
		    long rgb, long lw, long filled, long mode)
{
  wt_gc gc;
  draw_args a;

  init_gc (&gc, rgb, lw, mode);
  a.a[0] = x;
  a.a[1] = y;
  a.a[2] = w;
  a.a[3] = h;
  a.a[4] = r;
  a.a[5] = filled != 0;
  do_draw (id, &gc, fn_round_rect, &a);
}

/* An arc of the ellipse in the given rectangle, from angle a1 through a2,
   in 64ths of a degree counter-clockwise from three o'clock; filled, it is
   a pie slice.  */
void sw_arc (long id, long x, long y, long w, long h, long a1, long a2,
	     long rgb, long lw, long filled, long mode)
{
  wt_gc gc;
  draw_args a;

  init_gc (&gc, rgb, lw, mode);
  a.a[0] = x;
  a.a[1] = y;
  a.a[2] = w;
  a.a[3] = h;
  a.a[4] = a1;
  a.a[5] = a2;
  do_draw (id, &gc, filled ? fn_fill_arc : fn_arc, &a);
}

static void fn_polyline (cairo_t *cr, wt_gc *gc, void *arg)
{
  draw_args *a = arg;
  double o = stroke_offset (gc);
  long i;

  cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);
  for (i = 0; i < a->n; i++)
    {
      if (i == 0)
	{
	  cairo_move_to (cr, a->xs[i] + o, a->ys[i] + o);
	}
      else
	{
	  cairo_line_to (cr, a->xs[i] + o, a->ys[i] + o);
	}
    }
  if (a->a[1] != 0)
    {
      cairo_close_path (cr);
    }
  cairo_stroke (cr);
}

/* A polygon through n points, given by arrays of Simula integers; outlined
   it is closed only if closed is non-zero.  */
void sw_polygon (long id, long xs[], long ys[], long n, long rgb, long lw,
		 long filled, long closed, long mode)
{
  wt_gc gc;
  draw_args a;

  if (n <= 0)
    {
      return;
    }
  init_gc (&gc, rgb, lw, mode);
  a.xs = xs;
  a.ys = ys;
  a.n = n;
  a.a[0] = 1;
  a.a[1] = closed;
  do_draw (id, &gc, filled ? fn_polygon : fn_polyline, &a);
}

/* Text with its baseline at y.  */
void sw_text (long id, long x, long y, char *t, long len, long font, long rgb,
	      long mode)
{
  wt_gc gc;
  draw_args a;

  if (len <= 0)
    {
      return;
    }
  init_gc (&gc, rgb, 1, mode);
  gc.font = font;
  a.a[0] = x;
  a.a[1] = y;
  a.a[2] = 0;
  a.s = t;
  a.len = len;
  do_draw (id, &gc, fn_text, &a);
}

/* Copies an area of the window to another place in it.  */
void sw_copy (long id, long sx, long sy, long w, long h, long dx, long dy)
{
  wt_gc gc;
  copy_args c;
  int plane;

  c.src = snapshot (id, (int) sx, (int) sy, (int) w, (int) h, &plane);
  if (c.src == NULL)
    {
      return;
    }
  init_gc (&gc, 0, 1, SW_DRAW);
  c.sx = sx;
  c.sy = sy;
  c.w = w;
  c.h = h;
  c.dx = dx;
  c.dy = dy;
  c.plane = plane;
  do_draw (id, &gc, fn_copy, &c);
  cairo_surface_destroy (c.src);
}

/* Fonts ------------------------------------------------------------------- */

static wt_font *font_of (long fid)
{
  return fid > 0 && fid <= nfonts ? fonts[fid - 1] : NULL;
}

/* An already loaded font with the same description, or a new one.  */
static long cached_font (PangoFontDescription *d)
{
  long i;

  for (i = 0; i < nfonts; i++)
    {
      if (pango_font_description_equal (fonts[i]->desc, d))
	{
	  pango_font_description_free (d);
	  return fonts[i]->fid;
	}
    }
  return load_font (d)->fid;
}

/* A font of a family -- helvetica, times, courier, sans, serif, monospace
   or any installed family -- with a size in pixels.  */
long sw_font (char *family, long flen, long px, long bold, long italic)
{
  PangoFontDescription *d = pango_font_description_new ();
  char *name = c_string (family, flen);
  const char *mapped = family_for (name);

  sw_open ();
  if (strcmp (mapped, "sans-serif") == 0 && name[0] != '\0'
      && strcasecmp (name, "sans") != 0)
    {
      char *list = malloc (strlen (name) + 16);

      sprintf (list, "%s, sans-serif", name);
      pango_font_description_set_family (d, list);
      free (list);
    }
  else
    {
      pango_font_description_set_family (d, mapped);
    }
  free (name);
  pango_font_description_set_weight (d, bold ? PANGO_WEIGHT_BOLD
				     : PANGO_WEIGHT_NORMAL);
  pango_font_description_set_style (d, italic ? PANGO_STYLE_ITALIC
				    : PANGO_STYLE_NORMAL);
  pango_font_description_set_absolute_size (d, (px > 0 ? px : 13) * PANGO_SCALE);
  return cached_font (d);
}

/* A font from an X font name or alias such as "fixed" or "9x15".  */
long sw_font_named (char *xname, long len)
{
  char *name = c_string (xname, len);
  long fid;

  sw_open ();
  fid = cached_font (parse_font_name (name));
  free (name);
  return fid;
}

long sw_font_ascent (long fid)
{
  wt_font *f = font_of (fid);

  return f != NULL ? f->ascent : 0;
}

long sw_font_descent (long fid)
{
  wt_font *f = font_of (fid);

  return f != NULL ? f->descent : 0;
}

long sw_font_max_width (long fid)
{
  wt_font *f = font_of (fid);

  return f != NULL ? f->maxw : 0;
}

long sw_char_width (long fid, long rank)
{
  wt_font *f = font_of (fid);

  return f != NULL && rank >= 0 && rank < 256 ? f->width[rank] : 0;
}

long sw_text_width (long fid, char *t, long len)
{
  wt_font *f = font_of (fid);
  long i, w = 0;

  if (f == NULL)
    {
      return 0;
    }
  for (i = 0; i < len; i++)
    {
      w += f->width[(unsigned char) t[i]];
    }
  return w;
}

/* Colours and the display --------------------------------------------------- */

/* The 0xRRGGBB value of a colour name or #RRGGBB, or -1.  */
long sw_color (char *name, long len)
{
  char *n = c_string (name, len);
  long rgb = parse_color (n);

  free (n);
  return rgb;
}

long sw_display_width (void)
{
  SDL_Rect r;

  sw_open ();
  return SDL_GetDisplayUsableBounds (SDL_GetPrimaryDisplay (), &r) ? r.w
    : 1920;
}

long sw_display_height (void)
{
  SDL_Rect r;

  sw_open ();
  return SDL_GetDisplayUsableBounds (SDL_GetPrimaryDisplay (), &r) ? r.h
    : 1080;
}

/* The pointer position relative to a window.  */
void sw_pointer (long id, long *x, long *y)
{
  wt_win *w = win_of (id);
  float px, py;
  int ax, ay;

  pump ();
  if (w == NULL || w == &root_win)
    {
      *x = (long) pointer_x;
      *y = (long) pointer_y;
      return;
    }
  pointer_in (w, &px, &py);
  abs_origin (w, &ax, &ay);
  *x = (long) px - ax;
  *y = (long) py - ay;
}

/* The pressed mouse buttons, bit n for button n.  */
long sw_buttons (void)
{
  return buttons_down;
}

void sw_set_clipboard (char *t, long len)
{
  char *u = latin1_to_utf8 (t, len);

  sw_open ();
  SDL_SetClipboardText (u);
  free (u);
}

/* Events ------------------------------------------------------------------ */

/* Delivers one event, waiting for one if block is non-zero; sw_delivered
   tells whether a handler was called.  */
void sw_pump (long block)
{
  sw_open ();
  delivered = 0;
  pump ();
  while (q_len == 0 && block)
    {
      SDL_Event sev;
      Sint32 timeout = next_alarm ();

      present_all ();
      if (script != NULL || !script_started)
	{
	  Uint64 now = SDL_GetTicks ();
	  Sint32 st = script_next > now ? (Sint32) (script_next - now) : 1;

	  timeout = timeout < 0 || st < timeout ? st : timeout;
	}
      if (SDL_WaitEventTimeout (&sev, timeout))
	{
	  translate (&sev);
	}
      pump ();
    }
  if (q_len > 0)
    {
      wt_event e = queue[q_head];
      wt_win *w;

      q_head = (q_head + 1) % QUEUE_SIZE;
      q_len--;
      w = win_of (e.window);
      /* The focus may have moved since the key was queued.  */
      if (e.kind == SW_KEY && w != NULL && focus_win != NULL
	  && viewable (focus_win) && top_of (focus_win) == top_of (w))
	{
	  w = focus_win;
	}
      if (w != NULL && w != &root_win && !w->destroyed && w->handler != NULL)
	{
	  delivered = 1;
	  cim_call (w->handler, "iiiic", (long) e.kind, (long) e.x, (long) e.y,
		    (long) e.detail, e.ch);
	}
    }
}

long sw_ticks (void)
{
  return (long) SDL_GetTicks ();
}

long sw_delivered (void)
{
  return delivered;
}

/* The number of events waiting.  */
long sw_pending (void)
{
  sw_open ();
  pump ();
  return q_len;
}

void sw_flush (void)
{
  present_all ();
}

void sw_sleep (long usecs)
{
  present_all ();
  SDL_DelayNS ((Uint64) usecs * 1000);
}
