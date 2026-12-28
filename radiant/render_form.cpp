#include "render.hpp"
#include "layout.hpp"
#include "view.hpp"
#include "event.hpp"
#include "form_controls.hpp"
#include "tagged.hpp"
#include "lib/memtrack.h"
#include "lib/font/font.h"

#include "lib/log.h"
// str.h included via view.hpp
#include <string.h>
#include <stddef.h>
#include <stdlib.h>
#include <math.h>

/**
 * Rendering support for HTML form controls.
 * Provides native-like appearance for form elements.
 */

// Helper to create a Color from RGBA values
static inline Color make_color(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
    Color c;
    c.r = r; c.g = g; c.b = b; c.a = a;
    return c;
}

static FontProp* form_render_font(ViewBlock* block, FormControlProp* form,
                                  bool is_placeholder) {
    if (is_placeholder && form && form->placeholder_paint && form->placeholder_paint->font) {
        return form->placeholder_paint->font;
    }
    return block ? block->font : nullptr;
}

static Color form_text_color(ViewBlock* block, FormControlProp* form,
                             bool is_placeholder) {
    Color text_color;
    if (is_placeholder) {
        const FormPlaceholderProp* paint = form ? form->placeholder_paint.get() : nullptr;
        text_color = (paint && paint->has_color) ? paint->color : make_color(117, 117, 117);
        if (paint && paint->has_opacity) {
            text_color.a = clamp_byte_round((float)text_color.a * paint->opacity);
        }
    } else if (block && block->in_line && block->inl()->has_color) {
        text_color.r = block->inl()->color.r;
        text_color.g = block->inl()->color.g;
        text_color.b = block->inl()->color.b;
        text_color.a = block->inl()->color.a;
    } else {
        text_color = make_color(0, 0, 0);
    }
    return text_color;
}

static Color form_control_text_color(ViewBlock* block, FormControlProp* form,
                                     bool disabled, uint8_t disabled_value) {
    return disabled ? make_color(disabled_value, disabled_value, disabled_value)
                    : form_text_color(block, form, false);
}

static Color form_accent_color(ViewBlock* block, bool disabled) {
    if (disabled) {
        return make_color(128, 128, 128);
    }
    if (block && block->in_line && block->inl()->has_accent_color) {
        return block->inl()->accent_color;
    }
    return make_color(0, 0, 0);
}

static Color form_meter_color(const HtmlGaugeValues& gauge) {
    // Match the value and optimum to their low, middle or high region.
    int value_region = gauge.value < gauge.low ? 0 : gauge.value > gauge.high ? 2 : 1;
    int optimum_region = gauge.optimum < gauge.low ? 0 : gauge.optimum > gauge.high ? 2 : 1;
    int distance = abs(value_region - optimum_region);
    if (distance == 0) return make_color(24, 128, 56);
    if (distance == 1) return make_color(186, 117, 0);
    return make_color(196, 43, 28);
}

bool render_html_gauge_plan(ViewBlock* block, float x, float y, HtmlGaugePaint* out) {
    if (!block || !out || (block->tag() != MARKUP_NAME_PROGRESS && block->tag() != MARKUP_NAME_METER))
        return false;
    DomElement* element = block->as_element();
    if (layout_specified_keyword(element, CSS_PROPERTY_APPEARANCE) == CSS_VALUE_NONE)
        return false;
    HtmlGaugeValues gauge = {};
    if (!radiant_html_gauge_values(element, &gauge)) return false;
    LayoutContentBox box = layout_content_box(block);
    if (box.width <= 0.0f || box.height <= 0.0f) return false;
    out->track = {x + box.offset_x, y + box.offset_y, box.width, box.height};
    out->value = out->track;
    out->track_color = make_color(226, 228, 231);
    out->value_color = gauge.progress
        ? (block->in_line && block->inl()->has_accent_color
            ? block->inl()->accent_color : make_color(0, 103, 192))
        : form_meter_color(gauge);

    bool vertical = layout_block_inline_axis_is_vertical(block);
    bool forward = layout_logical_start_is_physical_start(block, vertical ? LAYOUT_AXIS_Y : LAYOUT_AXIS_X);
    float& offset = vertical ? out->value.y : out->value.x;
    float& extent = vertical ? out->value.height : out->value.width;
    if (!gauge.determinate) {
        // A centered segment distinguishes the indeterminate snapshot from any determinate fill.
        offset += extent * (1.0f / 3.0f);
        extent *= 1.0f / 3.0f;
    } else {
        float length = extent * (float)radiant_html_gauge_fraction(gauge);
        if (!forward) offset += extent - length;
        extent = length;
    }
    return true;
}

void render_html_gauge(RasterRenderContext* rdcon, ViewBlock* block) {
    float scale = rdcon->raster_scale;
    HtmlGaugePaint plan;
    if (!render_html_gauge_plan(block, rdcon->block.x / scale + block->x,
                                     rdcon->block.y / scale + block->y, &plan)) return;
    Rect track = {plan.track.x * scale, plan.track.y * scale,
                  plan.track.width * scale, plan.track.height * scale};
    Rect value = {plan.value.x * scale, plan.value.y * scale,
                  plan.value.width * scale, plan.value.height * scale};
    render_painter_fill_context_rect(rdcon, &track, plan.track_color.c);
    if (value.width > 0.0f && value.height > 0.0f)
        render_painter_fill_context_rect(rdcon, &value, plan.value_color.c);
}

static float form_scroll_to_reveal(float scroll, float caret_start, float caret_extent,
                                  float viewport_extent, float margin) {
    if (caret_start - scroll < margin) scroll = caret_start - margin;
    else if (caret_start + caret_extent - scroll > viewport_extent - margin)
        scroll = caret_start + caret_extent - viewport_extent + margin;
    return scroll > 0.0f ? scroll : 0.0f;
}

static float form_text_align_offset(ViewBlock* block, float content_w,
                                    float text_w) {
    if (!block || !block->blk || text_w <= 0.0f || text_w >= content_w) {
        return 0.0f;
    }
    CssEnum align = block->block()->text_align;
    if (align == CSS_VALUE_CENTER) {
        return (content_w - text_w) * 0.5f;
    }
    if (align == CSS_VALUE_RIGHT || align == CSS_VALUE_END) {
        return content_w - text_w;
    }
    return 0.0f;
}

// Helper to draw a filled rectangle
static void fill_rect(RasterRenderContext* rdcon, float x, float y, float w, float h, Color color) {
    Rect rect = {x, y, w, h};
    render_painter_fill_context_rect(rdcon, &rect, color.c);
}

struct TextControlSelectionPaint {
    RasterRenderContext* rdcon;
    ViewBlock* block;
    Color color;
    float scale;
    float text_origin_x;
    float scroll_x;
    float scroll_y;
    float border_css;
    float padding_css;
    bool use_text_origin;
    bool underline;
    float underline_offset;
};

static TextControlSelectionPaint text_control_selection_paint(RasterRenderContext* rdcon,
        ViewBlock* block, Color color, float scale, float scroll_x, float scroll_y) {
    TextControlSelectionPaint paint = {};
    paint.rdcon = rdcon;
    paint.block = block;
    paint.color = color;
    paint.scale = scale;
    paint.scroll_x = scroll_x;
    paint.scroll_y = scroll_y;
    return paint;
}

static void paint_text_control_selection_rect(float x, float y, float w, float h,
                                              void* userdata) {
    TextControlSelectionPaint* paint = (TextControlSelectionPaint*)userdata;
    if (!paint || !paint->rdcon || !paint->block || w <= 0.0f || h <= 0.0f) return;

    float rx = paint->rdcon->block.x + x * paint->scale;
    if (paint->use_text_origin) {
        float local_x = x - paint->block->x - paint->border_css - paint->padding_css;
        rx = paint->text_origin_x + local_x * paint->scale - paint->scroll_x;
    } else {
        rx -= paint->scroll_x;
    }
    float ry = paint->rdcon->block.y + y * paint->scale - paint->scroll_y;
    float height = h * paint->scale;
    if (paint->underline) {
        ry += paint->underline_offset * paint->scale;
        height = paint->scale;
    }
    fill_rect(paint->rdcon, rx, ry, w * paint->scale, height, paint->color);
}

// Helper to draw a filled circle using RdtVector
static void fill_circle(RasterRenderContext* rdcon, float cx, float cy, float radius, Color color) {
    RdtPath* p = rdt_path_new();
    rdt_path_add_circle(p, cx, cy, radius, radius);
    rc_fill_path(rdcon, p, color, RDT_FILL_WINDING, render_state_current_transform(rdcon));
    rdt_path_free(p);
}

// Helper to draw a circle outline (ring) using RdtVector
static void stroke_circle(RasterRenderContext* rdcon, float cx, float cy, float radius, Color color, float stroke_width) {
    RdtPath* p = rdt_path_new();
    rdt_path_add_circle(p, cx, cy, radius, radius);
    rc_stroke_path(rdcon, p, color, stroke_width, RDT_CAP_BUTT, RDT_JOIN_MITER, NULL, 0, render_state_current_transform(rdcon));
    rdt_path_free(p);
}

// Helper to draw a 3D border effect (inset or outset)
static void draw_3d_border(RasterRenderContext* rdcon, float x, float y, float w, float h,
                           bool inset, float border_width) {
    Color dark = make_color(128, 128, 128);   // shadow
    Color light = make_color(208, 208, 208);  // highlight (visible against white bg)

    if (inset) {
        // Inset: dark on top/left, light on bottom/right
        // Top edge
        fill_rect(rdcon, x, y, w, border_width, dark);
        // Left edge
        fill_rect(rdcon, x, y, border_width, h, dark);
        // Bottom edge
        fill_rect(rdcon, x, y + h - border_width, w, border_width, light);
        // Right edge
        fill_rect(rdcon, x + w - border_width, y, border_width, h, light);
    } else {
        // Outset: light on top/left, dark on bottom/right
        // Top edge
        fill_rect(rdcon, x, y, w, border_width, light);
        // Left edge
        fill_rect(rdcon, x, y, border_width, h, light);
        // Bottom edge
        fill_rect(rdcon, x, y + h - border_width, w, border_width, dark);
        // Right edge
        fill_rect(rdcon, x + w - border_width, y, border_width, h, dark);
    }
}

static bool form_border_has_visible_side(BorderProp* border) {
    if (!border) return false;
    for (int i = 0; i < 4; i++) {
        if (border->width.values[i] > 0.0f && border->styles[i] != CSS_VALUE_NONE &&
            border->styles[i] != CSS_VALUE_HIDDEN) return true;
    }
    return false;
}

static bool form_border_has_author_override(BorderProp* border) {
    if (!border) return false;
    for (int i = 0; i < 4; i++) {
        if (border->width.specificities[i] > 0 ||
            border->style_specificities[i] > 0 ||
            border->color_specificities[i] > 0) return true;
    }
    return false;
}

static float form_control_border_left_width(ViewBlock* block, bool has_css_border,
                                            bool use_default_border) {
    if (has_css_border && block->bound && block->boundary_mut()->border) {
        return block->boundary()->border->width.left;
    }
    return use_default_border ? 1.0f : 0.0f;
}

struct FormControlBox {
    float s;
    float x;
    float y;
    float w;
    float h;
    DocState* state;
    BorderProp* css_border;
    bool has_css_background;
    bool has_css_border;
    bool use_default_border;
    bool disabled;
};

static FormControlBox form_control_box(RasterRenderContext* rdcon, ViewBlock* block) {
    FormControlBox box;
    box.s = rdcon->raster_scale;
    box.x = rdcon->block.x + block->x * box.s;
    box.y = rdcon->block.y + block->y * box.s;
    box.w = block->width * box.s;
    box.h = block->height * box.s;
    box.state = rdcon->ui_context && rdcon->ui_context->document
        ? (DocState*)rdcon->ui_context->document->state : nullptr;
    box.has_css_background = block->bound && block->boundary_mut()->background;
    box.css_border = block->bound ? block->boundary()->border : nullptr;
    box.has_css_border = form_border_has_visible_side(box.css_border);
    box.use_default_border = !form_border_has_author_override(box.css_border);
    box.disabled = form_control_is_disabled(box.state, static_cast<View*>(block));
    return box;
}

static bool form_control_has_focus(const FormControlBox* box, ViewBlock* block) {
    return box && box->state && focus_get(box->state) == static_cast<View*>(block);
}

static void paint_default_text_control_box(RasterRenderContext* rdcon, ViewBlock* block,
                                           const FormControlBox* box) {
    if (!rdcon || !block || !box) return;
    if (block->form_storage() && block->form_storage()->appearance_none) return;

    // author borders are already painted; the fallback must follow their inner curve.
    if (!box->has_css_background) {
        Color bg = make_color(255, 255, 255);
        float bx = box->x, by = box->y, bw = box->w, bh = box->h;
        Corner radius = box->css_border
            ? radiant_corner_scaled(&box->css_border->radius, box->s) : Corner{};
        constrain_corner_radii(&radius, bw, bh);
        if (box->has_css_border && block->bound && block->boundary_mut()->border) {
            float bl = block->boundary()->border->width.left * box->s;
            float br = block->boundary()->border->width.right * box->s;
            float bt = block->boundary()->border->width.top * box->s;
            float bb = block->boundary()->border->width.bottom * box->s;
            bx += bl; by += bt;
            bw -= bl + br; bh -= bt + bb;
            radius = radiant_corner_inset_edges(&radius, bt, br, bb, bl);
        }
        if (bw > 0.0f && bh > 0.0f) {
            if (radiant_corner_has_radius(&radius)) {
                RdtPath* path = render_path_create_rounded_rect({bx, by, bw, bh}, &radius);
                rc_fill_path(rdcon, path, bg, RDT_FILL_WINDING, render_state_current_transform(rdcon));
                rdt_path_free(path);
            } else {
                fill_rect(rdcon, bx, by, bw, bh, bg);
            }
        }
    }
    if (box->use_default_border) {
        draw_3d_border(rdcon, box->x, box->y, box->w, box->h, true, 1 * box->s);
    }
}

/**
 * Render a simple string at the given position using the specified font.
 * @param rdcon Render context
 * @param text The UTF-8 string to render
 * @param x X position in physical pixels
 * @param y Y position in physical pixels (baseline)
 * @param font Font properties to use
 * @param color Text color
 */
struct FormGlyphRun {
    const unsigned char* cursor;
    const unsigned char* end;
    FontHandle* font_handle;
    FontStyleDesc style;
    bool render_bitmap;
};

struct FormGlyphStep {
    const unsigned char* start;
    LoadedGlyph* glyph;
};

static float form_render_pixel_ratio(RasterRenderContext* rdcon) {
    return rdcon ? ui_context_raster_scale(rdcon->ui_context) : 1.0f;
}

static void form_glyph_run_init(FormGlyphRun* run, FontHandle* font_handle,
                                FontProp* font, const char* text,
                                size_t byte_len, bool render_bitmap) {
    if (!run) return;
    run->cursor = (const unsigned char*)text;
    run->end = run->cursor ? run->cursor + byte_len : NULL;
    run->font_handle = font_handle;
    run->style = font_style_desc_from_prop(font);
    run->render_bitmap = render_bitmap;
}

static bool form_glyph_run_next(FormGlyphRun* run, FormGlyphStep* step) {
    if (!run || !step || !run->cursor || !run->end || !run->font_handle) return false;
    while (run->cursor < run->end) {
        const unsigned char* glyph_start = run->cursor;
        uint32_t codepoint;
        int bytes = str_utf8_decode((const char*)run->cursor,
                                    (size_t)(run->end - run->cursor),
                                    &codepoint);
        if (bytes <= 0) { run->cursor++; continue; }
        run->cursor += bytes;
        step->start = glyph_start;
        if (codepoint == 0) codepoint = text_nul_glyph_codepoint(run->font_handle);
        step->glyph = font_load_glyph(run->font_handle, &run->style,
                                      codepoint, run->render_bitmap);
        return true;
    }
    return false;
}

static void render_simple_string_range(RasterRenderContext* rdcon, const char* text,
                                       size_t text_len, float x, float y,
                                       FontProp* font, Color color) {
    if (!text || text_len == 0 || !font || !rdcon->ui_context) return;

    // Setup font for rendering
    FontBox fbox = {0};
    setup_font(rdcon->ui_context, &fbox, font);
    if (!font_box_handle(&fbox)) {
        return;
    }

    // Save current color and set text color
    Color saved_color = rdcon->color;
    rdcon->color = color;

    // Get font metrics (all in physical pixels after setup_font)
    const FontMetrics* _fm = font_get_metrics(font_box_handle(&fbox));
    float ascender = _fm ? (_fm->hhea_ascender * ui_context_raster_scale(rdcon->ui_context)) : 12.0f;

    FormGlyphRun run;
    form_glyph_run_init(&run, font_box_handle(&fbox), font, text, text_len, true);
    FormGlyphStep step;
    float pen_x = x;
    while (form_glyph_run_next(&run, &step)) {
        if (!step.glyph) {
            pen_x += font->font_size * 0.5f;  // fallback advance
            continue;
        }

        // Draw the glyph
        draw_glyph(rdcon, &step.glyph->bitmap,
                   lroundf(pen_x + step.glyph->bitmap.bearing_x),
                   lroundf(y + ascender - step.glyph->bitmap.bearing_y));

        // Advance pen position
        pen_x += step.glyph->advance_x;
    }

    // Restore color
    rdcon->color = saved_color;
}

void render_simple_string(RasterRenderContext* rdcon, const char* text, float x, float y,
                          FontProp* font, Color color) {
    render_simple_string_range(rdcon, text, text ? strlen(text) : 0,
                               x, y, font, color);
}

/**
 * F4 helper: measure rendered width of a UTF-8 string up to `byte_count`
 * bytes using the same per-glyph advance loop the caret math uses.
 * Returns logical pixels after removing the font raster scale; callers lower
 * through `s` only at the paint boundary.
 */
static float measure_input_text_width(RasterRenderContext* rdcon, FontProp* font,
                                      const char* text, int byte_count) {
    if (!text || byte_count <= 0 || !font || !rdcon->ui_context) return 0.0f;
    FontBox fbox = {0};
    setup_font(rdcon->ui_context, &fbox, font);
    if (!font_box_handle(&fbox)) return 0.0f;
    return layout_measure_utf8_text_width(font_box_handle(&fbox), font, text,
                                          (size_t)byte_count,
                                          form_render_pixel_ratio(rdcon));
}

/**
 * F4 helper: build a heap-allocated masked copy of `src` where every
 * Unicode codepoint is replaced with U+25CF (BLACK CIRCLE, 3 UTF-8 bytes
 * "\xE2\x97\x8F"). Caller owns the returned buffer (mem_free()). Length is
 * codepoint_count * 3; nul-terminated. Returns nullptr on OOM.
 *
 * Also writes the substituted byte count for an arbitrary input byte
 * offset to *out_offset_map (one entry per source codepoint boundary)
 * when out_offset_map is non-null — used for caret-X math so the caret
 * lands on the correct masked-glyph boundary.
 */
static bool password_reveal_covers(uint32_t cp_start,
                                   uint32_t cp_end,
                                   uint32_t reveal_start,
                                   uint32_t reveal_end) {
    return reveal_start < reveal_end &&
        cp_start >= reveal_start && cp_end <= reveal_end;
}

// All password projections must skip malformed bytes identically or caret and
// display offsets diverge from the rendered mask.
static bool password_next_utf8_span(const unsigned char** cursor,
                                    const unsigned char* end,
                                    const unsigned char* start,
                                    uint32_t* cp_start,
                                    uint32_t* cp_end,
                                    int* bytes) {
    while (*cursor < end) {
        *cp_start = (uint32_t)(*cursor - start);
        uint32_t codepoint;
        *bytes = str_utf8_decode((const char*)*cursor,
            (size_t)(end - *cursor), &codepoint);
        if (*bytes <= 0) {
            (*cursor)++;
            continue;
        }
        *cp_end = *cp_start + (uint32_t)*bytes;
        *cursor += *bytes;
        return true;
    }
    return false;
}

static char* build_password_display(const char* src,
                                    size_t src_len,
                                    uint32_t reveal_start,
                                    uint32_t reveal_end, size_t* out_len) {
    if (!src) return nullptr;
    uint32_t display_len = 0;
    const unsigned char* p = (const unsigned char*)src;
    const unsigned char* p_end = p + src_len;
    const unsigned char* src_start = p;
    uint32_t cp_start, cp_end;
    int bytes;
    while (password_next_utf8_span(&p, p_end, src_start, &cp_start, &cp_end, &bytes)) {
        display_len += password_reveal_covers(cp_start, cp_end,
            reveal_start, reveal_end) ? (uint32_t)bytes : 3;
    }
    char* out = (char*)mem_alloc((size_t)display_len + 1, MEM_CAT_RENDER);
    if (!out) return nullptr;

    p = (const unsigned char*)src;
    uint32_t out_i = 0;
    while (password_next_utf8_span(&p, p_end, src_start, &cp_start, &cp_end, &bytes)) {
        if (password_reveal_covers(cp_start, cp_end, reveal_start, reveal_end)) {
            memcpy(out + out_i, src_start + cp_start, (size_t)bytes);
            out_i += (uint32_t)bytes;
        } else {
            out[out_i++] = (char)0xE2;
            out[out_i++] = (char)0x97;
            out[out_i++] = (char)0x8F;
        }
    }
    out[out_i] = '\0';
    *out_len = out_i;
    return out;
}

/**
 * F4 helper: convert a UTF-8 byte offset in the source value to the
 * corresponding byte offset in the password rendering. Masked codepoints
 * become 3-byte bullets; the temporarily revealed codepoint keeps its
 * original UTF-8 bytes.
 */
static int password_display_byte_offset(const char* src,
                                        int src_byte_off,
                                        uint32_t reveal_start,
                                        uint32_t reveal_end) {
    if (!src || src_byte_off <= 0) return 0;
    int display = 0;
    const unsigned char* p = (const unsigned char*)src;
    const unsigned char* p_end = (const unsigned char*)src + src_byte_off;
    const unsigned char* src_start = (const unsigned char*)src;
    uint32_t cp_start, cp_end;
    int bytes;
    while (password_next_utf8_span(&p, p_end, src_start, &cp_start, &cp_end, &bytes)) {
        if (password_reveal_covers(cp_start, cp_end, reveal_start, reveal_end)) {
            display += bytes;
        } else {
            display += 3;
        }
    }
    return display;
}

static uint32_t utf8_byte_offset_for_codepoints(const char* text, uint32_t len,
                                                uint32_t codepoints) {
    if (!text || codepoints == 0) return 0;
    uint32_t seen = 0;
    uint32_t i = 0;
    while (i < len && seen < codepoints) {
        unsigned char b = (unsigned char)text[i];
        uint32_t step = 1;
        if (b >= 0xF0) step = 4;
        else if (b >= 0xE0) step = 3;
        else if (b >= 0xC0) step = 2;
        if (i + step > len) step = 1;
        i += step;
        seen++;
    }
    return i > len ? len : i;
}

struct TextControlDisplayText {
    const char* value_text;
    uint32_t value_len;
    const char* text;
    size_t text_len;
    uint32_t selection_start;
    uint32_t selection_end;
    uint32_t preedit_start;
    uint32_t preedit_end;
    uint32_t preedit_caret_byte;
    char* preedit_display;
    bool has_preedit;
    bool is_placeholder;
};

static char* build_preedit_display_text(FormControlProp* form,
                                        DocState* form_state,
                                        View* owner,
                                        const char* value,
                                        uint32_t value_len,
                                        uint32_t selection_start,
                                        uint32_t selection_end,
                                        uint32_t* out_preedit_start,
                                        uint32_t* out_preedit_end,
                                        uint32_t* out_caret_byte,
                                        size_t* out_len) {
    // The preedit is the document's, not the control's (ES18/F7): ask on behalf
    // of this control and get null unless it is the one being composed into.
    uint32_t pre_len = 0, pre_caret = 0;
    const char* preedit = editing_composition_preedit(
        form_state, static_cast<View*>(owner), &pre_len, &pre_caret);
    if (!form || !preedit || pre_len == 0) return nullptr;
    if (!value) { value = ""; value_len = 0; }

    uint32_t start = tc_utf16_to_utf8_offset(value, value_len, selection_start);
    uint32_t end = tc_utf16_to_utf8_offset(value, value_len, selection_end);
    if (start > end) { uint32_t t = start; start = end; end = t; }
    if (start > value_len) start = value_len;
    if (end > value_len) end = value_len;

    uint32_t caret_in_preedit = utf8_byte_offset_for_codepoints(
        preedit, pre_len, pre_caret);
    char* display = mem_join3(value, start, preedit, pre_len, value + end,
                              value_len - end, MEM_CAT_RENDER);
    if (!display) return nullptr;

    if (out_preedit_start) *out_preedit_start = start;
    if (out_preedit_end) *out_preedit_end = start + pre_len;
    if (out_caret_byte) *out_caret_byte = start + caret_in_preedit;
    *out_len = (size_t)value_len - (end - start) + pre_len;
    return display;
}

static void resolve_text_control_display_text(FormControlProp* form,
                                              DocState* state,
                                              View* view,
                                              const char* value_text,
                                              uint32_t value_len,
                                              bool placeholder_requires_text,
                                              TextControlDisplayText* out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!value_text) value_text = "";
    out->value_text = value_text;
    out->value_len = value_len;
    out->text = value_text;
    out->text_len = value_len;

    form_control_get_selection(state, view, &out->selection_start,
                               &out->selection_end, NULL);
    out->has_preedit = form && editing_composition_preedit(state, view, NULL, NULL) != NULL;
    if (out->has_preedit) {
        out->preedit_display = build_preedit_display_text(form, state, view, value_text,
            out->value_len, out->selection_start, out->selection_end,
            &out->preedit_start, &out->preedit_end,
            &out->preedit_caret_byte, &out->text_len);
        if (out->preedit_display) out->text = out->preedit_display;
    } else if (out->text_len == 0) {
        bool can_use_placeholder = !placeholder_requires_text ||
            (form && form->placeholder_length != 0);
        if (can_use_placeholder) {
            out->text = form ? form->placeholder : nullptr;
            out->text_len = form ? form->placeholder_length : 0;
            out->is_placeholder = true;
        }
    }
}

/**
 * Render a text input control (text, password, email, etc.)
 */
static void render_text_input(RasterRenderContext* rdcon, ViewBlock* block, FormControlProp* form) {
    FormControlBox fc = form_control_box(rdcon, block);
    float s = fc.s;  // scale factor for CSS -> physical pixels
    float x = fc.x;
    float y = fc.y;
    bool has_css_border = fc.has_css_border;
    bool use_default_border = fc.use_default_border && !form->appearance_none;

    paint_default_text_control_box(rdcon, block, &fc);

    // Source value vs displayed value. F4: for password fields we substitute
    // every codepoint with U+25CF so the existing measurement and rendering
    // paths can treat it uniformly. The unmasked `src_text` is still used
    // for caret-byte→codepoint mapping.
    DocState* state = fc.state;
    bool focused_here = form_control_has_focus(&fc, block);
    TextControlDisplayText display;
    StrView value = form->display_value();
    resolve_text_control_display_text(form, state, static_cast<View*>(block),
                                      value.str, (uint32_t)value.length, false, &display);
    const char* src_text = display.text;
    uint32_t selection_start = display.selection_start;
    uint32_t selection_end = display.selection_end;
    uint32_t preedit_start = display.preedit_start;
    uint32_t preedit_end = display.preedit_end;
    uint32_t preedit_caret_byte = display.preedit_caret_byte;
    lam::Temp<char> preedit_display(display.preedit_display);
    bool has_preedit = display.has_preedit;
    bool is_placeholder = display.is_placeholder;
    bool is_password = !has_preedit && !is_placeholder && src_text &&
        form_input_kind_is(form->input_type, FORM_INPUT_KIND_PASSWORD);
    uint32_t password_reveal_start = 0;
    uint32_t password_reveal_end = 0;
    if (is_password && focused_here) {
        DocState* reveal_state = block->doc ? (DocState*)block->doc->state : nullptr;
        form_control_password_reveal_get(reveal_state, static_cast<View*>(block),
                                         &password_reveal_start, &password_reveal_end);
    }
    lam::Temp<char> mask_buf;
    const char* text = src_text;
    size_t text_len = display.text_len;
    if (is_password) {
        mask_buf.reset(build_password_display(src_text, text_len,
            password_reveal_start, password_reveal_end, &text_len));
        if (mask_buf) text = mask_buf.get();
    }
    FontProp* render_font = form_render_font(block, form, is_placeholder);

    // Compute text area position (shared by text rendering and caret)
    Rect content = editing_geometry_text_control_content_box(block);
    float text_x = x + content.x * s;
    float font_size_scaled = render_font ? render_font->font_size * s : 16.0f * s;
    float text_y = y + content.y * s + (content.height * s - font_size_scaled) / 2.0f;
    float content_right = text_x + content.width * s;
    float content_w     = content_right - text_x;
    float text_w = (text && text_len && render_font)
        ? measure_input_text_width(rdcon, render_font, text, (int)text_len) * s // INT_CAST_OK: form byte length.
        : 0.0f;
    float text_origin_x = text_x + form_text_align_offset(block, content_w, text_w);

    // F4: compute caret X (logical, before scroll) so we can clamp scroll_x
    // to keep the caret inside the content box. Done up-front so the same
    // scroll offset is applied to text, selection and caret rendering.
    float caret_x_logical = 0.0f;
    int caret_byte = 0;
    if (focused_here && !is_placeholder && text && render_font &&
        (has_preedit || caret_get_offset(state, &caret_byte))) {
        int src_len = (int)display.text_len; // INT_CAST_OK: form byte length.
        if (has_preedit) caret_byte = (int)preedit_caret_byte;
        if (caret_byte > src_len) caret_byte = src_len;
        bool used_shared_geometry = false;
        if (!has_preedit && !is_password) {
            EditingCaretRect caret_rect;
            if (editing_geometry_text_control_caret_rect(rdcon->ui_context,
                    block, (uint32_t)caret_byte,
                    &caret_rect)) {
                float border_css = form_control_border_left_width(block,
                    has_css_border, use_default_border);
                float padding_css = block->bound
                    ? block->boundary()->padding.left : FormDefaults::TEXT_PADDING_H;
                caret_x_logical = (caret_rect.x - block->x - border_css - padding_css) * s;
                used_shared_geometry = true;
            }
        }
        if (!used_shared_geometry) {
            int meas_byte = is_password
                ? password_display_byte_offset(src_text, caret_byte,
                    password_reveal_start, password_reveal_end)
                : caret_byte;
            caret_x_logical = measure_input_text_width(rdcon, render_font, text, meas_byte) * s;
        }
    }

    // F4: keep caret_x_logical within [margin, content_w - margin]. A small
    // margin (3 px) avoids the caret kissing the right border.
    if (focused_here && form && content_w > 0) {
        form->scroll_x = form_scroll_to_reveal(form->scroll_x,
            caret_x_logical / s, 0.0f, content_w / s, 3.0f);
    }
    float scroll_px = (form ? form->scroll_x : 0.0f) * s;

    uint32_t selection_start_byte = 0;
    uint32_t selection_end_byte = 0;
    bool paint_selection = focused_here && !has_preedit && !is_placeholder &&
        form->tc_initialized && selection_start != selection_end && text && text_len;
    if (paint_selection) {
        const char* value = form->current_value ? form->current_value : src_text;
        uint32_t value_len = form->current_value
            ? form->current_value_len : display.value_len;
        selection_start_byte = tc_utf16_to_utf8_offset(
            value, value_len, selection_start);
        selection_end_byte = tc_utf16_to_utf8_offset(
            value, value_len, selection_end);
    }

    // Draw selection highlight BEFORE the text so glyphs render on top
    // of the highlight (matches native widgets and CSS ::selection).
    if (paint_selection) {
        uint32_t a8_src = selection_start_byte;
        uint32_t b8_src = selection_end_byte;
        Color sel_color = make_color(0xB4, 0xD5, 0xFE, 0xFF); // CSS ::selection default
        if (block->in_line && block->inl()->has_selection_background_color) {
            sel_color = block->inl()->selection_background_color;
        }
        bool used_shared_selection = false;
        if (!is_password) {
            TextControlSelectionPaint paint = text_control_selection_paint(
                rdcon, block, sel_color, s, scroll_px, 0.0f);
            paint.text_origin_x = text_origin_x;
            paint.border_css = form_control_border_left_width(block,
                has_css_border, use_default_border);
            paint.padding_css = block->bound ? block->boundary()->padding.left
                : FormDefaults::TEXT_PADDING_H;
            paint.use_text_origin = true;
            used_shared_selection =
                editing_geometry_text_control_for_each_selection_rect(rdcon->ui_context,
                    block, a8_src, b8_src,
                    paint_text_control_selection_rect, &paint);
        }
        if (!used_shared_selection) {
            int a8 = is_password
                ? password_display_byte_offset(src_text, (int)a8_src,
                    password_reveal_start, password_reveal_end)
                : (int)a8_src;
            int b8 = is_password
                ? password_display_byte_offset(src_text, (int)b8_src,
                    password_reveal_start, password_reveal_end)
                : (int)b8_src;
            float ax = text_origin_x + measure_input_text_width(rdcon, render_font, text, a8) * s
                       - scroll_px;
            float bx = text_origin_x + measure_input_text_width(rdcon, render_font, text, b8) * s
                       - scroll_px;
            if (bx > ax) {
                fill_rect(rdcon, ax, text_y, bx - ax, font_size_scaled, sel_color);
            }
        }
    }

    if (text && text_len && render_font) {
        Color text_color = form_text_color(block, form, is_placeholder);
        // F4: glyph-based render works for both regular and password text
        // (mask_buf substitutes glyphs), with scroll_x applied uniformly.
        render_simple_string_range(rdcon, text, text_len, text_origin_x - scroll_px,
                                   text_y, render_font, text_color);
        if (paint_selection && block->in_line &&
            block->inl()->has_selection_color) {
            int start_byte = is_password
                ? password_display_byte_offset(src_text, (int)selection_start_byte,
                    password_reveal_start, password_reveal_end)
                : (int)selection_start_byte;
            int end_byte = is_password
                ? password_display_byte_offset(src_text, (int)selection_end_byte,
                    password_reveal_start, password_reveal_end)
                : (int)selection_end_byte;
            if (start_byte >= 0 && end_byte > start_byte &&
                (size_t)end_byte <= text_len) {
                float selected_x = text_origin_x - scroll_px +
                    measure_input_text_width(rdcon, render_font, text,
                                             start_byte) * s;
                render_simple_string_range(rdcon, text + start_byte,
                    (size_t)(end_byte - start_byte), selected_x, text_y,
                    render_font, block->inl()->selection_color);
            }
        }
    }

    if (has_preedit && preedit_display && render_font && preedit_end > preedit_start) {
        float ux0 = text_origin_x + measure_input_text_width(rdcon, render_font, text,
                                                      (int)preedit_start) * s - scroll_px;
        float ux1 = text_origin_x + measure_input_text_width(rdcon, render_font, text,
                                                      (int)preedit_end) * s - scroll_px;
        if (ux1 > ux0) {
            Color underline = make_color(0x33, 0x33, 0x33, 0xCC);
            fill_rect(rdcon, ux0, text_y + font_size_scaled - 2.0f * s,
                         ux1 - ux0, 1.0f * s, underline);
        }
    }

    // Draw caret if this input has focus
    if (focused_here) {
        // F4: respect global caret blink visibility.
        // Headless / first-frame rendering keeps it true so screenshot tests
        // see the caret.
        if (caret_is_visible(state)) {
            float caret_x = text_origin_x + caret_x_logical - scroll_px;
            float caret_y_pos = text_y;
            float caret_h = font_size_scaled;
            float caret_w = 2.0f * s;
            // The auto caret follows the control's text color on light and dark backgrounds.
            Color caret_color = radiant_caret_color_for_view(block);
            // the caret shares the glyph transform, including a scaled editor canvas.
            fill_rect(rdcon, caret_x, caret_y_pos, caret_w, caret_h, caret_color);
        }
    }


}

/**
 * Render a checkbox control.
 */
static void render_checkbox(RasterRenderContext* rdcon, ViewBlock* block, FormControlProp* form) {
    (void)form;
    FormControlBox fc = form_control_box(rdcon, block);
    float s = fc.s;
    float x = fc.x;
    float y = fc.y;
    float size = fc.w;

    DocState* state = fc.state;
    bool disabled = fc.disabled;
    bool checked = form_control_get_checked(state, static_cast<View*>(block));

    float border_w = fmaxf(1.0f * s, 1.0f);
    Color accent = form_accent_color(block, disabled);
    Color border_color = disabled ? make_color(128, 128, 128) : make_color(118, 118, 118);

    if (checked) {
        RdtPath* face = rdt_path_new();
        // checked checkboxes fill the native face with accent-color;
        // painting only the tick left the box visually unselected.
        rdt_path_add_rect(face, x, y, size, size, 2.0f * s, 2.0f * s);
        rc_fill_path(rdcon, face, accent, RDT_FILL_WINDING, render_state_current_transform(rdcon));
        rdt_path_free(face);
    } else {
        Color bg = disabled ? make_color(224, 224, 224) : make_color(255, 255, 255);
        fill_rect(rdcon, x, y, size, size, bg);

        RdtPath* box = rdt_path_new();
        float inset = border_w * 0.5f;
        rdt_path_add_rect(box, x + inset, y + inset, size - border_w, size - border_w,
                          1.5f * s, 1.5f * s);
        rc_stroke_path(rdcon, box, border_color, border_w, RDT_CAP_BUTT, RDT_JOIN_MITER, NULL, 0, render_state_current_transform(rdcon));
        rdt_path_free(box);
    }

    if (checked) {
        float inset = size * 0.22f;
        float cx1 = x + inset;
        float cy1 = y + size * 0.5f;
        float cx2 = x + size * 0.35f;
        float cy2 = y + size - inset;
        float cx3 = x + size - inset;
        float cy3 = y + inset;

        RdtPath* p = rdt_path_new();
        rdt_path_move_to(p, cx1, cy1);
        rdt_path_line_to(p, cx2, cy2);
        rdt_path_line_to(p, cx3, cy3);

        Color check_color = disabled ? make_color(245, 245, 245) : make_color(255, 255, 255);
        rc_stroke_path(rdcon, p, check_color, fmaxf(1.6f * s, 1.0f),
                       RDT_CAP_ROUND, RDT_JOIN_ROUND, NULL, 0, render_state_current_transform(rdcon));
        rdt_path_free(p);
    }


}

/**
 * Render a radio button control.
 */
static void render_radio(RasterRenderContext* rdcon, ViewBlock* block, FormControlProp* form) {
    (void)form;
    FormControlBox fc = form_control_box(rdcon, block);
    float s = fc.s;
    float x = fc.x;
    float y = fc.y;
    float size = fc.w;

    // Calculate center and radius
    float cx = x + size / 2;
    float cy = y + size / 2;
    float radius = size / 2;

    DocState* state = fc.state;
    bool disabled = fc.disabled;
    bool checked = form_control_get_checked(state, static_cast<View*>(block));

    // Background circle
    Color bg = disabled ? make_color(224, 224, 224) : make_color(255, 255, 255);
    fill_circle(rdcon, cx, cy, radius, bg);

    // Border circle
    // checked form controls use CSS accent-color; ignoring it made browser-blue controls render black.
    Color accent = form_accent_color(block, disabled);
    Color border_color = checked ? accent : make_color(118, 118, 118);
    float bw = 1 * s;
    stroke_circle(rdcon, cx, cy, radius - bw / 2, border_color, bw);

    // Inner dot if checked
    if (checked) {
        Color dot_color = accent;
        float dot_radius = radius * 0.4f;  // inner dot is ~40% of radio size
        fill_circle(rdcon, cx, cy, dot_radius, dot_color);
    }


}

/**
 * Render a button control.
 * If the button has CSS-styled background (from author stylesheet),
 * we skip the default gray background. Otherwise, render default button appearance.
 */
static void render_button(RasterRenderContext* rdcon, ViewBlock* block, FormControlProp* form) {
    FormControlBox fc = form_control_box(rdcon, block);
    float s = fc.s;
    float x = fc.x;
    float y = fc.y;
    float w = fc.w;
    float h = fc.h;

    // Check if button has CSS-specified background or border (from author stylesheet).
    // The background prop is only allocated when author CSS sets it, so its
    // existence alone means the author specified a background (including transparent).
    bool has_css_background = fc.has_css_background;
    bool use_default_border = fc.use_default_border;
    bool disabled = fc.disabled;

    if (!has_css_background && !form->appearance_none) {
        // No CSS background - render default button appearance
        // Background (light gray)
        Color bg = disabled ? make_color(200, 200, 200) : make_color(224, 224, 224);
        fill_rect(rdcon, x, y, w, h, bg);
    }
    if (!has_css_background && use_default_border && !form->appearance_none) {
        // 3D outset border (raised button appearance) - skip when author CSS
        // already specifies a border (rendered by render_block_view).
        draw_3d_border(rdcon, x, y, w, h, false, 1 * s);
    }
    // If CSS background/border is present, it's already rendered by render_block_view

    // For void elements like <input type="submit">, render value text directly
    // (child content rendering only works for <button>text</button> style elements)
    StrView label = form_button_label_text(block, form);
    if (!block->first_child && label.length && block->font) {
        Color text_color = form_text_color(block, form, false);

        // Measure text width for horizontal centering
        float text_width = measure_input_text_width(
            rdcon, block->font, label.str,
            (int)label.length) * s; // INT_CAST_OK: form text measurement API uses byte-count ints.

        float font_size_scaled = block->fontp()->font_size * s;
        float text_x = x + (w - text_width) / 2;
        float text_y = y + (h - font_size_scaled) / 2;
        render_simple_string_range(rdcon, label.str, label.length, text_x, text_y,
                                   block->font, text_color);
    }


}

static void render_file_input(RasterRenderContext* rdcon, ViewBlock* block,
                              FormControlProp* form) {
    FormControlBox fc = form_control_box(rdcon, block);
    const FormFileButtonProp& paint = form->file_button_paint
        ? *form->file_button_paint : FORM_FILE_BUTTON_DEFAULT;
    FontProp* button_font = paint.font ? paint.font : block->font;
    const char* button_label = "Choose File";
    const char* file_label = form->value && *form->value
        ? form->value : "No file chosen";
    if (!button_font) return;

    // The button is the file input's own paint target, not the host box.
    float label_width = measure_input_text_width(rdcon, button_font,
        button_label, (int)strlen(button_label)) * fc.s; // INT_CAST_OK: glyph API uses byte-count ints.
    float border_width = paint.draw_border
        ? paint.border_width * fc.s : 0.0f;
    float button_width = label_width +
        (paint.padding_left + paint.padding_right) * fc.s +
        2.0f * border_width;
    if (button_width > fc.w) button_width = fc.w;
    Color background = paint.has_background_color
        ? paint.background_color
        : make_color(239, 239, 239);
    fill_rect(rdcon, fc.x, fc.y, button_width, fc.h, background);
    if (border_width > 0.0f) {
        Color border_color = paint.border_color;
        fill_rect(rdcon, fc.x, fc.y, button_width, border_width, border_color);
        fill_rect(rdcon, fc.x, fc.y + fc.h - border_width,
                  button_width, border_width, border_color);
        fill_rect(rdcon, fc.x, fc.y, border_width, fc.h, border_color);
        fill_rect(rdcon, fc.x + button_width - border_width, fc.y,
                  border_width, fc.h, border_color);
    }

    Color button_color = paint.has_color
        ? paint.color
        : form_text_color(block, form, false);
    float button_text_y = fc.y + (fc.h - button_font->font_size * fc.s) * 0.5f;
    render_simple_string(rdcon, button_label,
        fc.x + border_width + paint.padding_left * fc.s,
        button_text_y, button_font, button_color);
    if (block->font && fc.w > button_width + 4.0f * fc.s) {
        render_simple_string(rdcon, file_label,
            fc.x + button_width + 4.0f * fc.s,
            fc.y + (fc.h - block->font->font_size * fc.s) * 0.5f,
            block->font, form_text_color(block, form, false));
    }
}

static bool form_has_background_declaration(DomElement* element) {
    StyleTree* style = element ? element->specified_style : nullptr;
    return style && (style_tree_get_declaration(style, CSS_PROPERTY_BACKGROUND) ||
                     style_tree_get_declaration(style, CSS_PROPERTY_BACKGROUND_COLOR));
}

static Color form_background_color(ViewBlock* block) {
    return block && block->bound && block->boundary()->background
        ? block->boundary()->background->color : make_color(255, 255, 255);
}

struct SelectOptionPaint {
    Color background;
    Color text;
    FontProp* font;
    float padding;
};

static SelectOptionPaint select_option_paint(ViewBlock* select, DomElement* option,
                                             bool selected, bool hovered,
                                             bool disabled, bool listbox) {
    SelectOptionPaint paint = {};
    paint.font = option && option->font ? option->font.get() : select->font.get();
    paint.text = form_text_color(select, select->form_storage(), false);
    paint.padding = select->bound ? select->boundary()->padding.left : 6.0f;
    // UA highlights remain fallbacks; an option's computed author colors win.
    if (hovered && !disabled) {
        paint.background = make_color(0, 120, 215);
        paint.text = make_color(255, 255, 255);
    } else if (selected) {
        paint.background = listbox
            ? (disabled ? make_color(212, 212, 212) : make_color(0, 120, 215))
            : make_color(230, 230, 230);
        // The popup's light selected-row fallback needs dark text even in a dark select.
        paint.text = listbox ? make_color(255, 255, 255) : make_color(0, 0, 0);
    }
    if (disabled) paint.text = make_color(128, 128, 128);
    if (!option) return paint;
    if (form_has_background_declaration(option)) {
        paint.background = form_background_color(lam::view_require_block(option));
        paint.text = option->in_line && option->inl()->has_color
            ? option->inl()->color : form_text_color(select, select->form_storage(), false);
    } else if (option->specified_style &&
               style_tree_get_declaration(option->specified_style, CSS_PROPERTY_COLOR) &&
               option->in_line && option->inl()->has_color) {
        paint.text = option->inl()->color;
    }
    if (option->bound && option->boundary()->padding.specificities[CSS_BOX_SIDE_LEFT] > 0) {
        paint.padding = option->boundary()->padding.left;
    }
    return paint;
}

// A listbox is a `multiple` select, or one with `size` above 1: its options are
// laid out as real rows inside the control rather than in a popup.
static bool form_select_is_listbox(const FormControlProp* form) {
    return form && (form->multiple || form->select_size > 1);
}

/**
 * Render a listbox's option rows (F21).
 *
 * These rows have real geometry from layout_form.cpp, but nothing painted them:
 * render_block_paint_self suppresses children for every form control that is
 * not a <button>, and render_select drew the *combo box* — an arrow well plus
 * the one selected option's text — over the whole box regardless. So a listbox
 * showed one label at the top and no selection at all, which is why multiple
 * selection had "nowhere to draw" before this.
 *
 * Selectedness is read from the DOM node bit, the same owner `:selected`,
 * `option.selected` and form submission read, so a set of selected rows needs
 * no separate painting state.
 */
static void render_select_listbox_rows(RasterRenderContext* rdcon, ViewBlock* block,
                                       FormControlProp* form,
                                       const FormControlBox* fc) {
    if (!block->is_element() || !block->font) return;
    float s = fc->s;
    // Rows are clipped to the control's own box: layout places every option,
    // including the ones past `size` rows, and this control does not scroll yet.
    Bound saved_clip = rdcon->block.clip;
    rdcon->block.clip = view_geometry_intersect_bound_rect(
        rdcon->block.clip, {fc->x, fc->y, fc->w, fc->h});

    StrBuf* label = strbuf_new_cap(32);
    for (DomElement* option = dom_select_next_option(block->as_element(), nullptr); option;
         option = dom_select_next_option(block->as_element(), option)) {
        if (option->height <= 0.0f || option->width <= 0.0f) continue;   // hidden row
        float row_x = fc->x + option->x * s;
        float row_y = fc->y + option->y * s;
        float row_w = option->width * s;
        float row_h = option->height * s;
        bool selected = dom_option_is_selected(option);
        SelectOptionPaint paint = select_option_paint(block, option, selected, false,
            fc->disabled || form_control_is_disabled(fc->state, option), true);
        if (paint.background.a) fill_rect(rdcon, row_x, row_y, row_w, row_h, paint.background);
        dom_option_label(option, label);
        if (label && label->length && paint.font) {
            float font_height = paint.font->font_height * s;
            render_simple_string_range(rdcon, label->str, label->length,
                row_x + paint.padding * s, row_y + (row_h - font_height) / 2,
                paint.font, paint.text);
        }
    }
    strbuf_free(label);
    rdcon->block.clip = saved_clip;
}

/**
 * Render a select dropdown (closed state).
 */
static void render_select(RasterRenderContext* rdcon, ViewBlock* block, FormControlProp* form) {
    FormControlBox fc = form_control_box(rdcon, block);
    float s = fc.s;
    float x = fc.x;
    float y = fc.y;
    float w = fc.w;
    float h = fc.h;

    // Background and border are painted by render_block_view using the UA
    // defaults set in resolve_htm_style.cpp (1px solid #767676, 2px radius,
    // white/disabled-grey bg). Only fall back to manual drawing if those
    // weren't set for some reason (e.g., author CSS removed them).
    bool has_css_background = fc.has_css_background;
    bool has_css_border = fc.has_css_border;
    bool use_default_border = fc.use_default_border && !form->appearance_none;
    DocState* state = fc.state;
    bool disabled = fc.disabled;
    int selected_index = form_control_get_selected_index(state, static_cast<View*>(block));

    float bw = 1 * s;
    if (!has_css_background && !form->appearance_none) {
        Color bg = disabled ? make_color(235, 235, 228) : make_color(255, 255, 255);
        fill_rect(rdcon, x, y, w, h, bg);
    }
    if (use_default_border) {
        Color border_color = make_color(118, 118, 118);
        fill_rect(rdcon, x, y, w, bw, border_color);
        fill_rect(rdcon, x, y + h - bw, w, bw, border_color);
        fill_rect(rdcon, x, y, bw, h, border_color);
        fill_rect(rdcon, x + w - bw, y, bw, h, border_color);
    } else if (has_css_border) {
        // Use actual CSS border width for arrow area inset below
        bw = block->boundary()->border->width.right * s;
    } else {
        bw = 0.0f;
    }

    // A listbox has no arrow and no single overlaid label: its rows *are* the
    // control's content, so paint them and stop (F21).
    if (form_select_is_listbox(form)) {
        render_select_listbox_rows(rdcon, block, form, &fc);
        return;
    }

    // Dropdown arrow area
    // CSS `appearance: none` suppresses the native dropdown chrome — skip
    // the gray arrow well and triangle so author CSS (background, ::after,
    // padding) controls the appearance.
    if (!form->appearance_none) {
        float arrow_width = FormDefaults::SELECT_ARROW_WIDTH * s;
        Color arrow_bg = form_has_background_declaration(block->as_element())
            ? form_background_color(block) : make_color(240, 240, 240);
        fill_rect(rdcon, x + w - arrow_width, y + bw, arrow_width - bw, h - 2 * bw, arrow_bg);

        // Arrow (simple triangle pointing down)
        Color arrow_color = form_control_text_color(block, form, disabled, 109);
        float arrow_x = x + w - arrow_width / 2;
        float arrow_y = y + h / 2;
        float arrow_size = 4 * s;
        // Approximate triangle with small rectangles
        for (int i = 0; i < (int)arrow_size; i++) {  // INT_CAST_OK: triangle row count
            float line_width = (arrow_size - i) * 2;
            fill_rect(rdcon, arrow_x - line_width / 2, arrow_y - arrow_size / 2 + i, line_width, 1 * s, arrow_color);
        }
    }

    // Render selected option text
    if (block->font && selected_index >= 0) {
        StrBuf* label = strbuf_new_cap(32);
        dom_option_label(dom_select_option_at_index(block, selected_index), label);
        if (label && label->length) {
            // Use actual CSS padding so text starts after the author-specified
            // left padding and is reserved on the right for any UA arrow well
            // or author chevron (e.g. ::after sibling).
            float pad_l, pad_r, bw_l, bw_r;
            if (block->bound) {
                pad_l = block->boundary()->padding.left * s;
                pad_r = block->boundary()->padding.right * s;
            } else {
                pad_l = pad_r = FormDefaults::TEXT_PADDING_H * s;
            }
            if (block->bound && block->boundary_mut()->border) {
                bw_l = block->boundary()->border->width.left * s;
                bw_r = block->boundary()->border->width.right * s;
            } else {
                bw_l = bw_r = bw;
            }
            float text_x = x + bw_l + pad_l;
            float content_right = x + w - bw_r - pad_r;
            float content_w = content_right - text_x;

            // Calculate text top position (vertically centered)
            float font_height_scaled = block->fontp()->font_height * s;
            float text_top = y + (h - font_height_scaled) / 2;

            // Text color: prefer CSS-resolved color (from `color` property),
            // fallback to dark grey when disabled, black otherwise. Matches
            // Chrome UA default behavior.
            Color text_color = form_control_text_color(block, form, disabled, 109);

            // Clip text to the select's content box so it doesn't overflow into
            // the right-padding area where the author chevron / UA arrow lives.
            if (content_w > 0) {
                Bound saved_clip = rdcon->block.clip;
                RenderClipScope clip_scope = {};
                const RdtMatrix* transform = render_state_current_transform(rdcon);
                if (transform) {
                    // text and its content clip must occupy the same transformed space.
                    Bound text_clip = {text_x, y, content_right, y + h};
                    clip_scope = render_clip_push_rect_scope(rdcon, &text_clip, transform);
                } else {
                    if (text_x > rdcon->block.clip.left) rdcon->block.clip.left = text_x;
                    if (content_right < rdcon->block.clip.right) rdcon->block.clip.right = content_right;
                }
                render_simple_string_range(rdcon, label->str, label->length,
                                           text_x, text_top, block->font, text_color);
                render_clip_pop_scope(rdcon, &clip_scope);
                rdcon->block.clip = saved_clip;
            } else {
                render_simple_string_range(rdcon, label->str, label->length,
                                           text_x, text_top, block->font, text_color);
            }
        }
        strbuf_free(label);
    }

}

/**
 * Render a select dropdown popup (when open).
 * Called separately from render_select to ensure it's drawn on top.
 */
void render_select_dropdown(RasterRenderContext* rdcon, ViewBlock* select, DocState* state) {
    if (!state) return;
    if (!select || !select->form_storage() || !form_control_is_dropdown_open(state, static_cast<View*>(select))) return;

    FormControlProp* form = select->form_storage();
    int selected_index = form_control_get_selected_index(state, static_cast<View*>(select));
    int hover_index = form_control_get_hover_index(state, static_cast<View*>(select));

    // Popup geometry is canonical interaction state in top-level logical
    // viewport coordinates. This paint boundary performs the only conversion.
    RdtDeviceRect popup = ui_context_logical_to_device_rect(rdcon->ui_context, {
        state->dropdown_x, state->dropdown_y,
        state->dropdown_width, state->dropdown_height,
    });
    float x = popup.x;
    float y = popup.y;
    float w = popup.width;
    float s = rdcon->raster_scale;

    // native option rows keep their intrinsic metric when the closed control
    // has an author-specified height
    SelectDropdownGeometry geometry = select_dropdown_geometry(state, form);
    float option_height = geometry.row_height * s;
    float h = popup.height;

    // Override clip to full viewport for overlay rendering (dropdown should not be clipped by parent containers)
    Bound saved_clip = rdcon->block.clip;
    rdcon->block.clip.left = 0;
    rdcon->block.clip.top = 0;
    rdcon->block.clip.right = rdcon->ui_context->surface->width;
    rdcon->block.clip.bottom = rdcon->ui_context->surface->height;

    // overlays bypass normal block painting, so consume the same computed surface and border.
    Color bg = form_background_color(select);
    fill_rect(rdcon, x, y, w, h, bg);

    // Dropdown border
    Color border_color = make_color(118, 118, 118);
    float bw = 1 * s;
    if (select->bound && form_border_has_author_override(select->boundary()->border)) {
        BorderProp* border = select->boundary()->border;
        border_color = border->colors[CSS_BOX_SIDE_LEFT];
        bw = border->styles[CSS_BOX_SIDE_LEFT] == CSS_VALUE_NONE ||
             border->styles[CSS_BOX_SIDE_LEFT] == CSS_VALUE_HIDDEN
            ? 0.0f : border->width.left * s;
    }
    fill_rect(rdcon, x, y, w, bw, border_color);
    fill_rect(rdcon, x, y + h - bw, w, bw, border_color);
    fill_rect(rdcon, x, y, bw, h, border_color);
    fill_rect(rdcon, x + w - bw, y, bw, h, border_color);

    // clip partial rows and long labels before the scrollbar gutter.
    float options_right = x + w - max(bw, geometry.scrollbar_width * s);
    Bound options_clip = view_geometry_intersect_bound_rect(rdcon->block.clip,
        {x + bw, y + bw, options_right - x - bw, h - 2 * bw});
    RenderClipScope options_scope = render_clip_push_rect_scope(rdcon, &options_clip, nullptr);
    rdcon->block.clip = options_clip;
    StrBuf* label = strbuf_new_cap(32);
    DomElement* option = dom_select_next_option(select->as_element(), nullptr);
    for (int i = 0; i < form->option_count && option; i++,
         option = dom_select_next_option(select->as_element(), option)) {
        float opt_y = y + i * option_height - geometry.scroll_y * s;
        if (opt_y + option_height <= y) continue;
        if (opt_y >= y + h) break;
        SelectOptionPaint paint = select_option_paint(select, option, i == selected_index,
            i == hover_index, form_control_is_disabled(state, option), false);
        if (paint.background.a) fill_rect(rdcon, x + bw, opt_y + bw,
            options_right - x - bw, option_height - bw, paint.background);

        // Get option text
        dom_option_label(option, label);
        if (label && label->length && paint.font) {
            // Calculate text position with padding
            float text_padding = paint.padding * s;
            float text_x = x + bw + text_padding;

            // Calculate text top position (vertically centered in option)
            // font_height is in CSS pixels, need to scale for physical pixels
            float font_height_scaled = paint.font->font_height * s;
            // Center text vertically: opt_y + (option_height - font_height) / 2
            float text_top = opt_y + (option_height - font_height_scaled) / 2;


            // Render the option text (y is top of text area, not baseline)
            render_simple_string_range(rdcon, label->str, label->length,
                                       text_x, text_top, paint.font, paint.text);
        }
    }
    strbuf_free(label);

    render_clip_pop_scope(rdcon, &options_scope);
    rdcon->block.clip = {0, 0, (float)rdcon->ui_context->surface->width,
        (float)rdcon->ui_context->surface->height};
    if (geometry.scrollbar_width > 0.0f) {
        float bar_x = x + w - geometry.scrollbar_width * s;
        fill_rect(rdcon, bar_x, y + bw, geometry.scrollbar_width * s - bw,
            h - 2 * bw, make_color(246, 246, 246));
        Color thumb = state->dropdown_dragging ? make_color(142, 142, 142) : make_color(192, 192, 192);
        rc_fill_rounded_rect(rdcon, bar_x + 2 * s, y + geometry.thumb_y * s,
            (geometry.scrollbar_width - 4) * s, geometry.thumb_height * s, 4 * s, 4 * s, thumb);
    }

    // Restore original clip
    rdcon->block.clip = saved_clip;

}

/**
 * Find the start-of-line byte offset for a given line number in text.
 * Line 0 starts at offset 0. Lines are delimited by '\n'.
 */
static int textarea_line_start(const char* text, size_t length, int line) {
    if (!text || line <= 0) return 0;
    int cur_line = 0;
    size_t i = 0;
    while (i < length) {
        if (text[i] == '\n') {
            cur_line++;
            if (cur_line == line) return (int)(i + 1); // INT_CAST_OK: textarea byte offset.
        }
        i++;
    }
    // past last line — return end of string
    return (int)i; // INT_CAST_OK: textarea byte offset.
}

/**
 * Compute line and column from a byte offset in the text.
 * Column is in bytes from line start.
 */
static void textarea_offset_to_line_col(const char* text, int byte_offset, int* out_line, int* out_col) {
    int line = 0, col = 0;
    if (text) {
        for (int i = 0; i < byte_offset; i++) {
            if (text[i] == '\n') {
                line++;
                col = 0;
            } else {
                col++;
            }
        }
    }
    *out_line = line;
    *out_col = col;
}

struct TextareaPaint {
    lam::Temp<char> initial_value;
    lam::Temp<char> preedit;
    TextControlDisplayText display;
    FontBox font;
    TextareaLineIterator lines;
    Color color;
    float line_height;
    float baseline;
};

static void prepare_textarea_paint(TextareaPaint* out, UiContext* ui, DocState* state,
        ViewBlock* block, float width) {
    FormControlProp* form = block->form_storage();
    uint32_t length = 0;
    const char* value = form_control_get_value(state, block, &length);
    if (!value) {
        // before first focus only, the textarea's children supply the value.
        out->initial_value.reset(tc_copy_initial_value(block->as_element(), &length));
        value = out->initial_value.get();
    }
    TextControlDisplayText& display = out->display;
    resolve_text_control_display_text(form, state, block, value, length, true, &display);
    out->preedit.reset(display.preedit_display);
    FontProp* prop = form_render_font(block, form, display.is_placeholder);
    out->color = form_text_color(block, form, display.is_placeholder);
    out->lines = editing_geometry_textarea_lines(ui, prop, display.text,
        (uint32_t)display.text_len, width, &out->font);
    out->line_height = (prop ? prop->font_size : 13.333f) * 1.4f;
    const FontMetrics* metrics = out->lines.font ? font_get_metrics(out->lines.font) : nullptr;
    float ascent = metrics ? metrics->hhea_ascender : 12.0f;
    float descent = metrics ? -metrics->hhea_descender : 4.0f;
    out->baseline = ascent + 0.5f * max(0.0f, out->line_height - ascent - descent);
}

bool render_paint_textarea_content(PaintList* paint, UiContext* ui, ViewBlock* block, Rect content) {
    if (!block->bound) {
        Rect local = editing_geometry_text_control_content_box(block);
        content = {content.x + local.x, content.y + local.y, local.width, local.height};
    }
    if (content.width <= 0 || content.height <= 0) return true;
    TextareaPaint field = {};
    DocState* state = ui && ui->document ? (DocState*)ui->document->state : nullptr;
    prepare_textarea_paint(&field, ui, state, block, content.width);
    if (!field.lines.length) return true;
    if (!field.lines.font) return false;

    size_t mark = paint->size();
    RdtPath* clip = render_path_create_rounded_rect(content, nullptr);
    if (!clip) return false;
    paint_push_clip(paint, clip, nullptr);
    rdt_path_free(clip);
    if (paint->size() == mark) return false;

    FormControlProp* form = block->form_storage();
    float top = content.y - form->scroll_y;
    uint32_t start, end;
    bool newline;
    while (top < content.y + content.height &&
            editing_geometry_next_textarea_line(&field.lines, &start, &end, &newline)) {
        if (start != end && top + field.line_height > content.y) {
            lam::Temp<char> line(mem_dup_n(field.lines.value + start, end - start, MEM_CAT_RENDER));
            PaintGlyphRun run = {};
            if (!render_text_init_glyph_run(&run, &field.font, field.color, line.get())) {
                paint->rewind(mark);
                return false;
            }
            run.x = content.x - form->scroll_x;
            run.baseline_y = top + field.baseline;
            run.direction = layout_text_used_direction(block) == CSS_VALUE_RTL
                ? FONT_TEXT_RTL_PARAGRAPH : FONT_TEXT_LTR_PARAGRAPH;
            if (!paint_owned_glyph_run(paint, &run, line)) {
                paint->rewind(mark);
                return false;
            }
        }
        top += field.line_height;
    }
    paint_pop_clip(paint);
    return true;
}

/**
 * Render a textarea control with multi-line text, caret, and placeholder.
 */
static void render_textarea(RasterRenderContext* rdcon, ViewBlock* block, FormControlProp* form) {
    FormControlBox fc = form_control_box(rdcon, block);
    float s = fc.s;
    float x = fc.x;
    float y = fc.y;
    float h = fc.h;

    paint_default_text_control_box(rdcon, block, &fc);

    DocState* state = fc.state;
    Rect content = editing_geometry_text_control_content_box(block);
    TextareaPaint field = {};
    prepare_textarea_paint(&field, rdcon->ui_context, state, block, content.width);
    TextControlDisplayText& display = field.display;
    const char* text = display.text;
    uint32_t preedit_start = display.preedit_start;
    uint32_t preedit_end = display.preedit_end;
    uint32_t preedit_caret_byte = display.preedit_caret_byte;
    bool has_preedit = display.has_preedit;
    bool is_placeholder = display.is_placeholder;
    FontProp* render_font = field.lines.prop;
    float content_x = x + content.x * s;
    float content_y = y + content.y * s;
    float content_w = content.width * s;
    float content_h = content.height * s;
    float font_size_scaled = render_font ? render_font->font_size * s : 13.333f * s;
    float line_height = field.line_height * s;
    if (content_w <= 0.0f || content_h <= 0.0f) return;

    // text, selection, IME and caret share the control's own transformed content clip.
    Bound content_clip = {content_x, content_y, content_x + content_w, content_y + content_h};
    Bound saved_clip = rdcon->block.clip;
    const RdtMatrix* content_transform = render_state_current_transform(rdcon);
    RenderClipScope clip_scope = render_clip_push_rect_scope(rdcon, &content_clip,
        content_transform);
    Bound glyph_clip = content_clip;
    // bitmap glyphs consume projected bounds rather than the vector clip stack.
    if (!content_transform || rdt_matrix_project_rect_bounds(content_transform,
            content_clip.left, content_clip.top, content_clip.right, content_clip.bottom,
            &glyph_clip.left, &glyph_clip.top, &glyph_clip.right, &glyph_clip.bottom)) {
        rdcon->block.clip = view_geometry_intersect_bound_rect(saved_clip,
            {glyph_clip.left, glyph_clip.top, glyph_clip.right - glyph_clip.left,
                glyph_clip.bottom - glyph_clip.top});
    }
    if (form->caret_scroll_pending && form_control_has_focus(&fc, block) &&
        !state->editing.pointer_selecting) {
        int caret_offset = 0;
        EditingCaretRect caret_rect;
        bool has_caret = has_preedit || caret_get_offset(state, &caret_offset);
        uint32_t caret_byte = has_preedit ? preedit_caret_byte
            : (caret_offset > 0 ? (uint32_t)caret_offset : 0);
        if (has_caret && editing_geometry_text_control_caret_rect_for_value(
                rdcon->ui_context, block, text, (uint32_t)display.text_len, caret_byte, &caret_rect)) {
            float caret_top = caret_rect.y - block->y - content.y;
            form->scroll_y = form_scroll_to_reveal(form->scroll_y,
                caret_top, caret_rect.height, content_h / s, 0.0f);
            form->caret_scroll_pending = 0;
        }
    }

    bool has_active_selection = false;
    int active_sel_start = 0, active_sel_end = 0;
    if (state && !is_placeholder && !has_preedit) {
        View* focused = focus_get(state);
        if (focused == static_cast<View*>(block) &&
            selection_get_anchor_range(state, focused, &active_sel_start, &active_sel_end)) {
            const char* value = form->value;
            int val_len = (int)display.value_len; // INT_CAST_OK: textarea selection byte offsets.
            if (active_sel_start < 0) active_sel_start = 0;
            if (active_sel_end > val_len) active_sel_end = val_len;
            has_active_selection = active_sel_start < active_sel_end && value;
        }
    }

    // draw selection highlight before textarea text, matching native text-control paint order
    if (has_active_selection && block->font) {
        Color sel_color = make_color(0x33, 0x99, 0xFF, 0x60);
        if (block->in_line && block->inl()->has_selection_background_color) {
            sel_color = block->inl()->selection_background_color;
        }
        TextControlSelectionPaint paint = text_control_selection_paint(rdcon, block,
            sel_color, s, form ? form->scroll_x * s : 0.0f, form ? form->scroll_y * s : 0.0f);
        editing_geometry_text_control_for_each_selection_rect(rdcon->ui_context,
            block, (uint32_t)active_sel_start,
            (uint32_t)active_sel_end, paint_text_control_selection_rect, &paint);
    }

    // Render text lines
    if (text && display.text_len && field.lines.font) {
        Color text_color = field.color;
        Color selected_text_color = make_color(255, 255, 255);
        if (block->in_line && block->inl()->has_selection_color) {
            selected_text_color = block->inl()->selection_color;
        }

        Color saved_color = rdcon->color;
        rdcon->color = text_color;

        float scroll_x_px = form ? form->scroll_x * s : 0.0f;
        float scroll_y_px = form ? form->scroll_y * s : 0.0f;
        float pen_y = content_y - scroll_y_px;
        uint32_t start, end;
        bool newline;
        while (pen_y <= y + h &&
                editing_geometry_next_textarea_line(&field.lines, &start, &end, &newline)) {
            // render this line's characters
            float pen_x = content_x - scroll_x_px;
            FormGlyphRun glyph_run;
            form_glyph_run_init(&glyph_run, field.lines.font, render_font,
                                text + start, end - start, true);
            FormGlyphStep glyph_step;
            while (form_glyph_run_next(&glyph_run, &glyph_step)) {
                LoadedGlyph* glyph = glyph_step.glyph;
                if (!glyph) {
                    pen_x += font_size_scaled * 0.5f;
                    continue;
                }

                if (pen_y + line_height >= y && pen_x + glyph->advance_x >= content_x &&
                    pen_x <= content_x + content_w) {
                    ptrdiff_t glyph_byte_off = glyph_step.start - (const unsigned char*)text;
                    bool selected_glyph = has_active_selection &&
                        glyph_byte_off >= active_sel_start &&
                        glyph_byte_off < active_sel_end;
                    rdcon->color = selected_glyph ? selected_text_color : text_color;
                    draw_glyph(rdcon, &glyph->bitmap,
                               lroundf(pen_x + glyph->bitmap.bearing_x),
                               lroundf(pen_y + field.baseline * s -
                                       glyph->bitmap.bearing_y));
                }
                pen_x += glyph->advance_x;
            }

            pen_y += line_height;
        }

        rdcon->color = saved_color;
    }

    // The preedit can cross soft wraps, so underline each visual segment.
    if (has_preedit && field.preedit && block->font && preedit_end > preedit_start) {
        Color underline = make_color(0x33, 0x33, 0x33, 0xCC);
        TextControlSelectionPaint paint = text_control_selection_paint(rdcon, block,
            underline, s, form ? form->scroll_x * s : 0.0f, form ? form->scroll_y * s : 0.0f);
        paint.underline = true;
        paint.underline_offset = block->fontp()->font_size - 2.0f;
        editing_geometry_text_control_for_each_selection_rect_for_value(rdcon->ui_context,
            block, field.preedit.get(), (uint32_t)display.text_len, preedit_start,
            preedit_end, paint_text_control_selection_rect, &paint);
    }

    // Draw caret if this textarea has focus. Note: do NOT gate on
    // !is_placeholder — when the value is empty and a placeholder is
    // shown, the caret still belongs at offset 0 (matches native
    // browser behavior).
    if (state) {
        View* focused = focus_get(state);
        int caret_off = 0;
        if (focused == static_cast<View*>(block) && caret_is_visible(state) &&
            (has_preedit || caret_get_offset(state, &caret_off))) {
            const char* value = text;
            int val_len = (int)display.text_len; // INT_CAST_OK: textarea caret byte offset.
            if (has_preedit) caret_off = (int)preedit_caret_byte;
            if (caret_off > val_len) caret_off = val_len;

            float caret_x = content_x;
            float caret_y_pos = content_y;
            bool used_shared_geometry = false;
            EditingCaretRect caret_rect;
            if (editing_geometry_text_control_caret_rect_for_value(rdcon->ui_context,
                    block, value, (uint32_t)display.text_len, (uint32_t)caret_off, &caret_rect)) {
                caret_x = x + (caret_rect.x - block->x) * s
                    - (form ? form->scroll_x * s : 0.0f);
                caret_y_pos = y + (caret_rect.y - block->y) * s
                    - (form ? form->scroll_y * s : 0.0f);
                used_shared_geometry = true;
            }
            if (!used_shared_geometry) {
                // compute caret line/column from byte offset
                int caret_line = 0, caret_col = 0;
                textarea_offset_to_line_col(value, caret_off, &caret_line, &caret_col);

                // compute caret y = content_y + caret_line * line_height
                caret_y_pos = content_y + caret_line * line_height -
                    (form ? form->scroll_y * s : 0.0f);

                // compute caret x by measuring text from line start to caret column
                if (value && caret_col > 0 && block->font) {
                FontBox fbox = {0};
                setup_font(rdcon->ui_context, &fbox, block->font);
                if (font_box_handle(&fbox)) {
                    float raster_scale = ui_context_raster_scale(rdcon->ui_context);
                    int line_off = textarea_line_start(value, display.text_len, caret_line);
                    caret_x = content_x + layout_measure_utf8_text_width(
                            font_box_handle(&fbox), block->font, value + line_off,
                            (size_t)caret_col, raster_scale) * s
                        - (form ? form->scroll_x * s : 0.0f);
                }
                }
            }

            float caret_h = font_size_scaled;
            float caret_w = 2.0f * s;

            // draw textarea caret via RdtVector
            Color ta_caret_color = radiant_caret_color_for_view(block);
            fill_rect(rdcon, caret_x, caret_y_pos, caret_w, caret_h, ta_caret_color);
        }
    }
    render_clip_pop_scope(rdcon, &clip_scope);
    rdcon->block.clip = saved_clip;

}

/**
 * Render a range slider control.
 */
static void render_range(RasterRenderContext* rdcon, ViewBlock* block, FormControlProp* form) {
    (void)form;
    FormControlBox fc = form_control_box(rdcon, block);
    float s = fc.s;
    float x = fc.x;
    float y = fc.y;
    float w = fc.w;
    float h = fc.h;
    DocState* state = fc.state;
    float range_value = form_control_get_range_value(state, static_cast<View*>(block));

    // Track
    float track_height = FormDefaults::RANGE_TRACK_HEIGHT * s;
    float track_y = y + (h - track_height) / 2;
    Color track_color = make_color(200, 200, 200);
    fill_rect(rdcon, x, track_y, w, track_height, track_color);

    // Thumb
    float thumb_size = FormDefaults::RANGE_THUMB_SIZE * s;
    float thumb_x = x + range_value * (w - thumb_size);
    float thumb_y = y + (h - thumb_size) / 2;
    float thumb_radius = thumb_size / 2;
    float thumb_cx = thumb_x + thumb_radius;
    float thumb_cy = thumb_y + thumb_radius;
    Color thumb_color = make_color(240, 240, 240);
    fill_circle(rdcon, thumb_cx, thumb_cy, thumb_radius, thumb_color);
    stroke_circle(rdcon, thumb_cx, thumb_cy, thumb_radius - s / 2,
                  make_color(180, 180, 180), s);

}

/**
 * Main entry point for rendering form controls.
 * Called from render_block_view when the block owns the form-control role.
 */

void render_form_control(RasterRenderContext* rdcon, ViewBlock* block) {
    if (!block || !block->form_control()) {
        return;
    }

    FormControlProp* form = block->form_storage();

    // CSS paints focus outlines through the cascade, including appearance:none.
    // Native glyphs, tracks and thumbs must not cover author-painted contents.
    if (form->appearance_none &&
        (form->control_type == FORM_CONTROL_CHECKBOX ||
         form->control_type == FORM_CONTROL_RADIO ||
         form->control_type == FORM_CONTROL_RANGE)) {
        return;
    }

    switch (form->control_type) {
    case FORM_CONTROL_TEXT:
        if (form_input_kind_is(form->input_type, FORM_INPUT_KIND_FILE)) {
            render_file_input(rdcon, block, form);
        } else {
            render_text_input(rdcon, block, form);
        }
        break;

    case FORM_CONTROL_CHECKBOX:
        render_checkbox(rdcon, block, form);
        break;

    case FORM_CONTROL_RADIO:
        render_radio(rdcon, block, form);
        break;

    case FORM_CONTROL_BUTTON:
        render_button(rdcon, block, form);
        break;

    case FORM_CONTROL_SELECT:
        render_select(rdcon, block, form);
        break;

    case FORM_CONTROL_TEXTAREA:
        render_textarea(rdcon, block, form);
        break;

    case FORM_CONTROL_RANGE:
        render_range(rdcon, block, form);
        break;

    case FORM_CONTROL_IMAGE:
        // The form-control dispatch owns the outer box and its paint scopes.
        render_media_image_content(rdcon, block);
        break;

    case FORM_CONTROL_HIDDEN:
        break;

    default:
        break;
    }
}
