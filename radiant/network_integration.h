#ifndef NETWORK_INTEGRATION_H
#define NETWORK_INTEGRATION_H

#include "lambda/input/css/dom_element.hpp"
#include "lambda/network/network_priority.h"

#ifdef __cplusplus
extern "C" {
#endif

// Forward declarations
struct NetworkResourceManager;
struct NetworkThreadPool;
struct EnhancedFileCache;
struct UiContext;

// HTML keyword lists use ASCII whitespace and ASCII case-insensitive matching.
bool radiant_html_has_token(const char* tokens, const char* token);

// adjust a destination's default priority using the HTML enumerated hint.
ResourcePriority radiant_html_fetch_priority(const char* keyword, ResourcePriority fallback);

/**
 * Initialize network support for a document.
 * Must be called before any network resources are loaded.
 * 
 * @param doc Document to enable network support for
 * @param thread_pool Shared thread pool (or NULL to create one)
 * @param file_cache Shared file cache (or NULL to create one)
 * @return 0 on success, -1 on error
 */
int radiant_init_network_support(DomDocument* doc,
                                  struct NetworkThreadPool* thread_pool,
                                  struct EnhancedFileCache* file_cache);

// parser-backed HTML template descendants cannot start document resources.
bool radiant_document_resource_is_active(DomNode* node);

// Live top-level documents queue image bytes without blocking layout or paint.
void radiant_request_live_image(DomDocument* doc, struct UiContext* ui, const char* source,
                                DomElement* owner = nullptr);
void radiant_network_wake_platform(void* user_data);

/**
 * Discover and queue all network resources in a document.
 * Traverses DOM tree to find:
 * - <link rel="stylesheet" href="...">
 * - <img src="...">
 * - @font-face url() in stylesheets
 * - <svg><use xlink:href="external.svg#id">
 * 
 * @param doc Document to discover resources for
 */
void radiant_discover_document_resources(DomDocument* doc);

// Queue stylesheet links introduced by the current connected DOM mutation batch.
void radiant_discover_inserted_stylesheet_resources(DomDocument* doc);
bool radiant_stylesheet_link_requests(DomElement* owner, const char* url);

// overlap parsed eager image requests with blocking CSS using the normal source selector.
bool radiant_image_is_eager(DomElement* image);
void radiant_prefetch_document_eager_images(DomDocument* doc);

// load waits for admitted eager images and used CSS backgrounds, not speculative resources.
bool radiant_document_has_pending_load_resources(DomDocument* doc);
bool radiant_document_has_pending_image_load_blockers(DomDocument* doc);

// Queue finite image dependencies and deliver ready resources before headless layout.
// This shares the layout CLI's bounded network wait without running script timers.
void radiant_prepare_snapshot_resources(struct UiContext* ui, DomDocument* doc);

/**
 * Discover and queue only remote @font-face resources in a document.
 * Local layout already loads CSS/images/scripts synchronously, but webfont files
 * need async cache registration before text measurement.
 */
void radiant_discover_document_font_resources(DomDocument* doc);

// Queue remote @font-face bytes during loader-stage CSS parsing. Registration
// remains deferred until the UiContext is available on the page thread.
void radiant_prefetch_document_font_resources(DomDocument* doc);

// Queue remote URL bytes from the selected element/pseudo cascades. A local
// cascade publishes new declarations only inside its subtree.
void radiant_prefetch_stylesheet_resources(DomDocument* doc, DomNode* root);
void radiant_prefetch_document_stylesheet_resources(DomDocument* doc);

/**
 * Check if document is fully loaded (all network resources completed).
 * 
 * @param doc Document to check
 * @return 1 if fully loaded, 0 if still loading
 */
int radiant_is_document_loaded(DomDocument* doc);

/**
 * Get document load progress (0.0 - 1.0).
 * 
 * @param doc Document to check
 * @return Progress as float (0.0 = nothing loaded, 1.0 = fully loaded)
 */
float radiant_get_document_progress(DomDocument* doc);

/**
 * Cleanup network support for a document.
 * Must be called before document destruction.
 * 
 * @param doc Document to cleanup
 */
void radiant_cleanup_network_support(DomDocument* doc);

#ifdef __cplusplus
}
#endif

#endif // NETWORK_INTEGRATION_H
