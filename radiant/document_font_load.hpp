#pragma once

#include "lib/font/css_font_load.h"

struct DomDocument;
struct UiContext;
struct FontContext;
struct FontFaceSource;
struct CssFontFaceDescriptor;

bool radiant_register_css_font_face_sources(FontContext* fonts, const CssFontFaceDescriptor* face,
    FontFaceSource* sources, int count, bool has_pending_sources, bool explicitly_loaded);

CssFontLoad* radiant_css_font_load_begin(DomDocument* doc, const char* font, size_t font_len,
    const char* text, size_t text_len, CssFontLoadStatus* status);
CssFontLoadStatus radiant_css_font_load_poll(DomDocument* doc, UiContext* ui, CssFontLoad* request);
bool radiant_css_font_load_check(const UiContext* ui, const CssFontLoad* request);
bool radiant_css_font_load_face(const CssFontLoad* request, size_t index, CssFontLoadFaceInfo* result);
void radiant_css_font_load_destroy(CssFontLoad* request);
