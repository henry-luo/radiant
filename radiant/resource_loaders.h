// resource_loaders.h
// Type-specific processing for loaded network resources

#ifndef RESOURCE_LOADERS_H
#define RESOURCE_LOADERS_H

#include "lambda/network/network_resource_manager.h"

#ifdef __cplusplus
extern "C" {
#endif

// Forward declarations
struct DomDocument;
struct DomElement;
struct UiContext;
struct CssStylesheet;
struct CssFontFaceDescriptor;
struct CssValue;

typedef void (*RadiantCssUrlVisitor)(const struct CssValue* value, void* context);

// Resource processing functions
// Shared file reader for stylesheet, SVG and document resource handlers.
char* radiant_read_resource_file(const char* path, size_t* out_size);
void process_css_resource(NetworkResource* res, struct DomDocument* doc);
void radiant_deliver_link_stylesheet(NetworkResource* res, DomDocument* doc, DomElement* owner, bool loaded);
void process_image_resource(NetworkResource* res, struct DomElement* img_element);
void process_font_resource(NetworkResource* res, const struct CssFontFaceDescriptor* font_face);
bool radiant_install_downloaded_font_face(struct UiContext* ui, NetworkResourceManager* manager,
    const char* local_path, const struct CssFontFaceDescriptor* font_face);
void process_svg_resource(NetworkResource* res, struct DomElement* use_element);
void process_html_resource(NetworkResource* res, struct DomDocument* doc);
void process_script_resource(NetworkResource* res, struct DomDocument* doc);

// Visit authored CSS url() values without changing their consumer-relative spelling.
// Values are borrowed only for the duration of the visitor call.
void radiant_for_each_css_value_resource_url(const struct CssValue* value,
                                             RadiantCssUrlVisitor visitor,
                                             void* context);
void radiant_for_each_stylesheet_resource_url(struct CssStylesheet* sheet,
                                              RadiantCssUrlVisitor visitor,
                                              void* context);

// Error handling
void handle_resource_failure(NetworkResource* res, struct DomDocument* doc);

#ifdef __cplusplus
}
#endif

#endif // RESOURCE_LOADERS_H
