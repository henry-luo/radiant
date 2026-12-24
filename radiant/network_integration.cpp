#include "network_integration.h"
#include "resource_loaders.h"
#include "radiant.hpp"
#include "view.hpp"
#include "layout.hpp"
#include "event.hpp"
#include "script_loop_host.hpp"
#include "platform.hpp"
#include "lambda/network/network_resource_manager.h"
#include "lambda/network/network_downloader.h"
#include "lambda/network/network_thread_pool.h"
#include "lambda/network/enhanced_file_cache.h"
#include "lambda/network/font_resource_faces.h"
#include "lambda/network/resource_processor_hook.h"
#include "lambda/input/css/dom_element.hpp"
#include "lib/log.h"
#include "lib/url.h"
#include "lib/mem.h"
#include "lib/time_util.h"
#include "lib/str.h"
#include "lib/uv_loop.h"
#include "lambda/input/css/css_font_face.hpp"
#include <time.h>

ResourcePriority radiant_html_fetch_priority(const char* keyword, ResourcePriority fallback) {
    // hints are relative to the destination's existing default; invalid values mean auto.
    if (keyword && str_ieq_cstr(keyword, "high") && fallback > PRIORITY_CRITICAL)
        return (ResourcePriority)(fallback - 1);
    if (keyword && str_ieq_cstr(keyword, "low") && fallback < PRIORITY_LOW)
        return (ResourcePriority)(fallback + 1);
    return fallback;
}

static void process_registered_font_resource(const CssFontFaceDescriptor* descriptor,
                                             void* user_data) {
    const NetworkResourceProcessor* processor = network_resource_processor_get();
    if (processor && processor->process_font) {
        processor->process_font((NetworkResource*)user_data, descriptor);
    }
}

static void font_resource_complete_callback(NetworkResource* res, void* user_data) {
    FontResourceFaceList* faces = (FontResourceFaceList*)user_data;
    font_resource_face_list_for_each(faces, process_registered_font_resource, res);
    font_resource_face_list_destroy(faces);
    res->user_data = NULL;
    res->on_complete = NULL;
}

static void attach_font_resource_callback(NetworkResource* res,
                                          const CssFontFaceDescriptor* face) {
    if (!res || res->type != RESOURCE_FONT) return;

    if (res->processed &&
        (res->state == STATE_COMPLETED || res->state == STATE_CACHED)) {
        const NetworkResourceProcessor* processor = network_resource_processor_get();
        if (processor && processor->process_font) processor->process_font(res, face);
        return;
    }

    if (res->on_complete && res->on_complete != font_resource_complete_callback) return;

    FontResourceFaceList* faces = (FontResourceFaceList*)res->user_data;
    if (!font_resource_face_list_add_unique(&faces, face)) return;
    res->user_data = faces;
    res->on_complete = font_resource_complete_callback;
}

// Helper: resolve a potentially relative URL against the document's base URL.
// Returns a heap-allocated absolute URL string (caller must free with mem_free).
// If resolution fails, returns a copy of the input.
static char* resolve_url(const char* href, DomDocument* doc) {
    // an already resolved request cannot depend on the document's <base>.
    Url* base = doc && href && !url_is_absolute_url(href) ? dom_document_resolve_url(doc) : nullptr;
    char* result = radiant_resolve_resource_url(href, base, MEM_CAT_NETWORK);
    if (base) url_destroy(base);
    return result;
}

static char* resolve_font_resource_url(const char* href, const char* stylesheet_url,
                                       DomDocument* doc) {
    if (stylesheet_url && url_is_absolute_url(stylesheet_url)) {
        Url* base = url_parse(stylesheet_url);
        char* result = base ? radiant_resolve_resource_url(href, base,
            MEM_CAT_NETWORK) : nullptr;
        if (base) url_destroy(base);
        if (result) return result;
    }
    return resolve_url(href, doc);
}

static bool queue_resolved_http_resource(DomDocument* doc, const char* href,
                                         ResourceType type, ResourcePriority priority,
                                         DomElement* owner) {
    if (!doc || !href || !document_dependency_admits(doc, href)) return false;
    char* abs_url = resolve_url(href, doc);
    bool queued = radiant_url_is_http(abs_url);
    if (queued) {
        // local documents can discover their first remote dependency after initial parsing.
        if (!doc->resource_manager) {
            network_downloader_init_shared();
            queued = radiant_init_network_support(doc, nullptr, nullptr) == 0;
        }
        if (queued) queued = resource_manager_load(
            doc->resource_manager, abs_url, type, priority, owner) != nullptr;
    }
    mem_free(abs_url);
    return queued;
}

// The loader can replace a document during script navigation before a window
// takes ownership. Register manager cleanup with DomDocument so every destroy
// path cancels its worker-owned resources before the DOM arena disappears.
static void destroy_document_network_support(DomDocumentResourceData* data) {
    DomDocument* doc = (DomDocument*)data;
    if (!doc || !doc->resource_manager) return;
    resource_manager_cancel_all(doc->resource_manager);
    resource_manager_destroy(doc->resource_manager);
    doc->resource_manager = nullptr;
    doc->fully_loaded = true;
}

// Initialize network support for a document
int radiant_init_network_support(DomDocument* doc,
                                  NetworkThreadPool* thread_pool,
                                  EnhancedFileCache* file_cache) {
    if (!doc) {
        log_error("network: radiant_init_network_support called with NULL document");
        return -1;
    }

    if (doc->resource_manager) {
        log_warn("network: document already has network support initialized");
        return 0;
    }

    log_debug("network: initializing network support for document");

    // Create resource manager
    doc->resource_manager = lam::own(resource_manager_create(doc, thread_pool, file_cache));
    if (!doc->resource_manager) {
        log_error("network: failed to create resource manager");
        return -1;
    }
    // cached fonts can complete during CSS discovery, before the window takes ownership.
    resource_manager_set_ui_context(doc->resource_manager, doc->js.host_ui_context);
    if (!dom_document_add_resource(doc, doc, destroy_document_network_support)) {
        log_error("network: failed to register document resource manager cleanup");
        destroy_document_network_support(doc);
        return -1;
    }

    // Record load start time
    doc->load_start_time = time_now_seconds();
    doc->fully_loaded = false;

    log_debug("network: network support initialized successfully");
    return 0;
}

void radiant_network_wake_platform(void* user_data) {
    (void)user_data;
    radiant_platform_post_empty_event();
}

static void live_image_complete(NetworkResource* resource, void* user_data) {
    (void)user_data;
    DomDocument* doc = resource && resource->manager ? resource->manager->document : nullptr;
    // Reflow the live tree instead of retaining an element that may be replaced while fetching.
    if (doc && doc->root) resource_manager_schedule_reflow(resource->manager, doc->root);
}

void radiant_request_live_image(DomDocument* doc, UiContext* ui, const char* source,
                                DomElement* owner) {
    if (!doc || !ui || !ui->async_script_navigation || ui->document != doc ||
        !radiant_url_is_http(source) || !document_dependency_admits(doc, source)) return;
    if (!doc->resource_manager) {
        network_downloader_init_shared();
        if (radiant_init_network_support(doc, nullptr, nullptr) != 0) return;
    }
    resource_manager_set_ui_context(doc->resource_manager, ui);
    if (!ui->headless) {
        resource_manager_set_wake_callback(doc->resource_manager, radiant_network_wake_platform, nullptr);
    }
    // decoding an existing request must not undo its owner's low-priority hint.
    NetworkResource* resource = owner ? nullptr : resource_manager_find(doc->resource_manager, source);
    if (!resource) resource = resource_manager_load(doc->resource_manager,
        source, RESOURCE_IMAGE, radiant_html_fetch_priority(
            owner ? owner->get_attribute("fetchpriority") : nullptr, PRIORITY_NORMAL), nullptr);
    // Existing element/font callbacks already arrange their own layout updates.
    if (resource && !resource->on_complete && !resource->processed && !network_resource_owner(resource, doc)) {
        resource->on_complete = live_image_complete;
    }
}

// Helper to query selector all matching elements
typedef struct NetworkSelectorWalk {
    const char* tag_name;
    void (*callback)(DomElement*, void*);
    void* user_data;
} NetworkSelectorWalk;

bool radiant_document_resource_is_active(DomNode* node) {
    // parser-backed template descendants remain in the native chain but are inert.
    for (DomNode* parent = node ? node->parent.get() : nullptr; parent; parent = parent->parent) {
        if (dom_element_is_html_tag(parent->as_element(), MARKUP_NAME_TEMPLATE)) return false;
    }
    return true;
}

static bool network_selector_visitor(DomNode* node, void* user_data) {
    NetworkSelectorWalk* walk = (NetworkSelectorWalk*)user_data;
    if (!node || !walk || !walk->callback || !node->is_element() ||
        !radiant_document_resource_is_active(node)) return true;
    DomElement* element = node->as_element();
    if (element->tag_name() && strcmp(element->tag_name(), walk->tag_name) == 0) {
        walk->callback(element, walk->user_data);
    }
    return true;
}

static void find_elements_by_selector(DomElement* root, const char* tag_name,
                                      void (*callback)(DomElement*, void*), void* user_data) {
    if (!root || !callback) return;
    NetworkSelectorWalk walk = {tag_name, callback, user_data};
    view_geometry_walk_dom_tree(root, network_selector_visitor, &walk);
}

static void discover_stylesheet_link(DomElement* link, void* user_data) {
    DomDocument* doc = (DomDocument*)user_data;
    const char* href = link->get_attribute("href");
    if (!href || !radiant_html_has_token(link->get_attribute("rel"), "stylesheet")) return;
    log_debug("network: discovered stylesheet: %s", href);
    // the parser loads local styles synchronously; the resource manager owns HTTP delivery.
    queue_resolved_http_resource(doc, href, RESOURCE_CSS,
        radiant_html_fetch_priority(link->get_attribute("fetchpriority"), PRIORITY_HIGH), link);
}

bool radiant_stylesheet_link_requests(DomElement* owner, const char* url) {
    if (!owner || !url || !dom_element_is_connected(owner) ||
        !radiant_document_resource_is_active(owner) ||
        !radiant_html_has_token(owner->get_attribute("rel"), "stylesheet")) return false;
    const char* href = owner->get_attribute("href");
    if (!href || !*href) return false;
    lam::Temp<char> absolute(resolve_url(href, owner->doc));
    return absolute && strcmp(absolute.get(), url) == 0;
}

static bool discover_stylesheet_tree_node(DomNode* node, void* document) {
    DomElement* element = node->as_element();
    if (!element || !radiant_document_resource_is_active(node)) return true;
    if (element->tag() == MARKUP_NAME_LINK) discover_stylesheet_link(element, document);
    if (DomElement* shadow = element->shadow_root_element()) {
        view_geometry_walk_dom_tree(shadow, discover_stylesheet_tree_node, document);
    }
    return true;
}

void radiant_discover_inserted_stylesheet_resources(DomDocument* doc) {
    if (doc->js.mutation_record_overflow) {
        view_geometry_walk_dom_tree(doc->root, discover_stylesheet_tree_node, doc);
        return;
    }
    // late links arrive outside the loader's document-wide discovery pass.
    for (int i = 0; i < doc->js.mutation_record_count; i++) {
        const DomJsMutationRecord& record = doc->js.mutation_records[i];
        if (record.kind != DOM_JS_MUTATION_CHILD_INSERT && record.kind != DOM_JS_MUTATION_TREE_REPLACE)
            continue;
        DomElement* subtree = record.target ? record.target->as_element() : nullptr;
        if (subtree && subtree->doc == doc && dom_element_is_connected(subtree))
            view_geometry_walk_dom_tree(subtree, discover_stylesheet_tree_node, doc);
    }
}

// Callback for <link> discovery during load.
static void discover_link_callback(DomElement* link, void* user_data) {
    DomDocument* doc = (DomDocument*)user_data;

    // Get rel attribute
    const char* rel = link->get_attribute("rel");
    if (!rel) return;

    // Get href attribute
    const char* href = link->get_attribute("href");
    if (!href) return;

    if (radiant_html_has_token(rel, "stylesheet")) {
        discover_stylesheet_link(link, doc);
    }
    else if (radiant_html_has_token(rel, "preload")) {
        // <link rel="preload" href="..." as="...">
        const char* as_type = link->get_attribute("as");
        if (!as_type) return;

        ResourceType rtype;
        ResourcePriority prio = PRIORITY_NORMAL;

        if (strcmp(as_type, "style") == 0) {
            rtype = RESOURCE_CSS;
            prio = PRIORITY_HIGH;
        } else if (strcmp(as_type, "font") == 0) {
            rtype = RESOURCE_FONT;
            prio = PRIORITY_HIGH;
        } else if (strcmp(as_type, "image") == 0) {
            rtype = RESOURCE_IMAGE;
            prio = PRIORITY_NORMAL;
        } else if (strcmp(as_type, "script") == 0) {
            rtype = RESOURCE_SCRIPT;
            prio = PRIORITY_NORMAL;
        } else if (strcmp(as_type, "fetch") == 0) {
            // fetch preloads hold opaque bytes; a JavaScript chunk is not an image.
            rtype = RESOURCE_PREFETCH;
        } else return;

        log_debug("network: discovered preload: %s (as=%s)", href, as_type);
        queue_resolved_http_resource(doc, href, rtype,
            radiant_html_fetch_priority(link->get_attribute("fetchpriority"), prio),
            rtype == RESOURCE_PREFETCH ? nullptr : link);
    }
}

static char* selected_image_source(DomDocument* doc, DomElement* img) {
    CssEngine* engine = (CssEngine*)doc->services.cached_css_engine;
    if (!engine && doc->resource_manager) engine = (CssEngine*)doc->resource_manager->css_engine;
    return layout_resolve_replaced_image_source(img, engine);
}

// Callback for <img> discovery
static void discover_img_callback(DomElement* img, void* user_data) {
    DomDocument* doc = (DomDocument*)user_data;
    lam::Temp<char> selected(selected_image_source(doc, img));
    const char* src = selected.get();
    if (!src) {
        log_debug("network: <img> without src attribute");
        return;
    }
    if (strncmp(src, "data:", 5) == 0) {
        // Data URI images are decoded synchronously by load_image(); queuing
        // them as network transfers produces false URL-format failures.
        log_debug("network: skipping data URI image for async discovery");
        return;
    }

    log_debug("network: discovered image: %s", src);

    // Resolve relative URL against document base
    queue_resolved_http_resource(doc, src, RESOURCE_IMAGE,
        radiant_html_fetch_priority(img->get_attribute("fetchpriority"), PRIORITY_NORMAL), img);
}

bool radiant_image_is_eager(DomElement* img) {
    const char* loading = img->get_attribute("loading");
    return !loading || !str_ieq_cstr(loading, "lazy");
}

static void prefetch_eager_img_callback(DomElement* img, void* user_data) {
    if (radiant_image_is_eager(img)) discover_img_callback(img, user_data);
}

static bool resource_element_can_form_box(DomNode* node) {
    for (DomNode* ancestor = node; ancestor; ancestor = ancestor->parent) {
        if (!ancestor->is_element()) continue;
        DisplayValue display = resolve_display_value(ancestor);
        if (display.outer == CSS_VALUE_NONE ||
            (ancestor == node && display.outer == CSS_VALUE_CONTENTS)) return false;
    }
    return true;
}

static void prefetch_snapshot_img_callback(DomElement* img, void* user_data) {
    // A lazy image without a possible box cannot contribute to the snapshot.
    if (radiant_image_is_eager(img) || resource_element_can_form_box(img))
        discover_img_callback(img, user_data);
}

void radiant_prefetch_document_eager_images(DomDocument* doc) {
    if (doc) find_elements_by_selector(doc->root, "img", prefetch_eager_img_callback, doc);
}

// Callback for <svg><use> discovery
static void discover_use_callback(DomElement* use, void* user_data) {
    DomDocument* doc = (DomDocument*)user_data;

    // Get xlink:href or href attribute (SVG 2 uses href)
    // namespace prefixes are aliases; resource identity uses the resolved namespace.
    const char* href = dom_element_attribute_value_ns(use, "http://www.w3.org/1999/xlink", "href");
    if (!href) {
        href = use->get_attribute("href");
    }

    if (!href) {
        log_debug("network: <use> without href attribute");
        return;
    }

    // Only load if external reference (contains # but doesn't start with #)
    if (!strchr(href, '#') || href[0] == '#') {
        return; // Internal reference, no network load needed
    }

    log_debug("network: discovered external SVG reference: %s", href);

    // Resolve relative URL against document base
    queue_resolved_http_resource(doc, href, RESOURCE_SVG, PRIORITY_NORMAL, use);
}

// Callback for <script src="..."> discovery
static void discover_script_callback(DomElement* script, void* user_data) {
    DomDocument* doc = (DomDocument*)user_data;
    // an attached script host owns preparation and fetching, including inert scripts.
    if (doc->js.prepare_inline_script || (script->rare_ext && script->rare_ext->script_already_started)) return;

    const char* src = script->get_attribute("src");
    if (!src) return;  // inline script, no download needed

    // Determine priority: defer/async scripts are lower priority
    const char* defer_attr = script->get_attribute("defer");
    const char* async_attr = script->get_attribute("async");
    const char* type = script->get_attribute("type");
    ResourcePriority priority = (defer_attr || async_attr ||
        (type && str_ieq_cstr(type, "module"))) ? PRIORITY_NORMAL : PRIORITY_HIGH;
    priority = radiant_html_fetch_priority(script->get_attribute("fetchpriority"), priority);

    char* abs_url = resolve_url(src, doc);
    log_debug("network: discovered <script src>: %s (priority=%d)", abs_url, priority);

    if (radiant_url_is_http(abs_url)) {
        resource_manager_load(doc->resource_manager, abs_url, RESOURCE_SCRIPT, priority, script);
    }
    mem_free(abs_url);
}

static void discover_document_font_resources(DomDocument* doc, bool attach_faces) {
    if (!doc || !doc->resource_manager ||
        !doc->stylesheets || doc->stylesheet_count <= 0) {
        return;
    }
    // detached/worker-loaded documents may prefetch bytes before a font owner
    // is bound; attach face delivery when host-side discovery runs again.
    attach_faces = attach_faces && doc->resource_manager->ui_context;

    for (int s = 0; s < doc->stylesheet_count; s++) {
        if (!doc->stylesheets[s]) continue;
        int face_count = 0;
        CssStylesheet* sheet = doc->stylesheets[s];
        Pool* face_pool = doc->document_pool ? doc->document_pool : sheet->pool;
        bool free_faces = (face_pool == NULL);
        const char* font_base_url = sheet->origin_url ? sheet->origin_url : NULL;
        CssFontFaceDescriptor** faces = css_extract_font_faces(
            sheet, font_base_url, face_pool, &face_count);
        for (int f = 0; f < face_count; f++) {
            if (!faces[f]) continue;
            // Try each src URL in order — queue the first HTTP URL found.
            for (int u = 0; u < faces[f]->src_count; u++) {
                const char* font_url = faces[f]->src_urls[u].url;
                if (!font_url) continue;
                if (!radiant_is_supported_web_font_source(
                        font_url, faces[f]->src_urls[u].format)) {
                    log_debug("network: skipping unsupported @font-face source: %s (format: %s)",
                              font_url, faces[f]->src_urls[u].format ? faces[f]->src_urls[u].format : "?");
                    continue;
                }
                char* abs_url = resolve_font_resource_url(font_url, font_base_url, doc);
                if (abs_url && url_is_absolute_url(abs_url) && radiant_url_is_http(abs_url)) {
                    log_debug("network: discovered @font-face url: %s (family: %s)",
                              abs_url, faces[f]->family_name ? faces[f]->family_name : "?");
                    NetworkResource* res = resource_manager_load(
                        doc->resource_manager, abs_url, RESOURCE_FONT, PRIORITY_HIGH, NULL);
                    if (attach_faces) attach_font_resource_callback(res, faces[f]);
                    mem_free(abs_url);
                    break;  // only queue first viable URL per @font-face
                }
                mem_free(abs_url);
            }
            // Also try the fallback src_url field.
            if (faces[f]->src_url && faces[f]->src_count == 0) {
                char* abs_url = resolve_font_resource_url(faces[f]->src_url, font_base_url, doc);
                if (abs_url && url_is_absolute_url(abs_url) && radiant_url_is_http(abs_url)) {
                    log_debug("network: discovered @font-face src_url: %s", abs_url);
                    NetworkResource* res = resource_manager_load(
                        doc->resource_manager, abs_url, RESOURCE_FONT, PRIORITY_HIGH, NULL);
                    if (attach_faces) attach_font_resource_callback(res, faces[f]);
                }
                mem_free(abs_url);
            }
        }
        if (free_faces && faces) {
            // css_extract_font_faces() heap-allocates when no pool is
            // available; async discovery owns those transient descriptors.
            for (int f = 0; f < face_count; f++) {
                css_font_face_descriptor_free(faces[f]);
            }
            mem_free(faces);
        }
    }
}

void radiant_discover_document_font_resources(DomDocument* doc) {
    if (!doc || !doc->resource_manager) {
        log_debug("network: font discovery called on document without network support");
        return;
    }

    discover_document_font_resources(doc, true);
    resource_manager_flush_layout_updates(doc->resource_manager);
}

void radiant_prefetch_document_font_resources(DomDocument* doc) {
    if (!doc || !doc->resource_manager) return;
    discover_document_font_resources(doc, false);
}

struct CssResourcePrefetchContext {
    DomDocument* doc;
    Url* document_base = nullptr;
    Pool* inline_parse_pool = nullptr;
    StyleTree* selected_style = nullptr;
    DomElement* element = nullptr;
    int queued = 0;
    bool check_load_blockers = false;
    bool pending = false;

    ~CssResourcePrefetchContext() {
        if (document_base) url_destroy(document_base);
        if (inline_parse_pool) pool_destroy(inline_parse_pool);
    }
};

struct CssResourceUrlContext {
    CssResourcePrefetchContext& prefetch;
    const char* source_file;
    Url* stylesheet_base = nullptr;
    const Url* base_url = nullptr;
};

static bool pending_document_resource(DomDocument* doc, const char* href) {
    NetworkResource* resource = doc && doc->resource_manager
        ? resource_manager_find(doc->resource_manager, href) : nullptr;
    // worker completion must reach its main-thread consumer before window.load.
    return resource && (!resource->processed || resource->state == STATE_PENDING ||
        resource->state == STATE_DOWNLOADING);
}

static void prefetch_css_resource_url(const CssValue* value, void* context) {
    const char* href = value->data.url;
    if (!*href || *href == '#') return;
    CssResourceUrlContext* source = (CssResourceUrlContext*)context;
    CssResourcePrefetchContext& prefetch = source->prefetch;
    if (!source->base_url) {
        // only URL-bearing values need a base. Reuse the document tree lookup for this pass.
        if (source->source_file && strcmp(source->source_file, "<inline-style>") != 0)
            source->stylesheet_base = url_parse(source->source_file);
        if (!source->stylesheet_base && !prefetch.document_base)
            prefetch.document_base = dom_document_resolve_url(prefetch.doc);
        source->base_url = source->stylesheet_base ? source->stylesheet_base : prefetch.document_base;
    }
    // resolve the request without rewriting custom tokens, whose base belongs to their consumer.
    Url* url = url_parse_with_base(href, source->base_url);
    // selected CSS URLs can initialize the document before any element resource exists.
    if (prefetch.check_load_blockers) {
        prefetch.pending = prefetch.pending || (url &&
            pending_document_resource(prefetch.doc, url_get_href(url)));
    } else if (radiant_url_is_http(url) && queue_resolved_http_resource(
            prefetch.doc, url_get_href(url), RESOURCE_PREFETCH, PRIORITY_LOW, nullptr)) {
        prefetch.queued++;
    }
    if (url) url_destroy(url);
}

static void prefetch_css_urls(CssResourcePrefetchContext& prefetch,
                              const CssValue* value, const char* source_file = nullptr) {
    CssResourceUrlContext context = {prefetch, source_file};
    radiant_for_each_css_value_resource_url(value, prefetch_css_resource_url, &context);
    if (context.stylesheet_base) url_destroy(context.stylesheet_base);
}

static bool prefetch_selected_css_property(StyleNode* node, void* context) {
    CssResourcePrefetchContext* prefetch = (CssResourcePrefetchContext*)context;
    if (prefetch->check_load_blockers && (prefetch->pending ||
        (node->property_code != CSS_PROPERTY_BACKGROUND &&
         node->property_code != CSS_PROPERTY_BACKGROUND_IMAGE))) return !prefetch->pending;
    CssDeclaration* declaration = style_tree_get_declaration(
        prefetch->selected_style, node->property_code);
    if (!declaration || !declaration->value) return true;
    if (prefetch->check_load_blockers) {
        CssDeclaration* other = style_tree_get_declaration(prefetch->selected_style,
            node->property_code == CSS_PROPERTY_BACKGROUND
                ? CSS_PROPERTY_BACKGROUND_IMAGE : CSS_PROPERTY_BACKGROUND);
        // an overriding longhand or shorthand can leave an unused speculative URL behind.
        if (other && css_declaration_cascade_compare(other, declaration) > 0) return true;
    }
    const CssValue* value = declaration->value;
    if (css_value_contains_pending_substitution(value)) {
        if (!prefetch->inline_parse_pool) prefetch->inline_parse_pool = pool_create();
        if (!prefetch->inline_parse_pool) return true;
        value = css_resolve_element_var_value(prefetch->inline_parse_pool,
            prefetch->element, value, declaration->property_code);
    }
    prefetch_css_urls(*prefetch, value, declaration->source_file);
    return true;
}

static bool element_has_pending_load_resource(DomDocument* doc, DomElement* element) {
    lam::Temp<char> selected;
    const char* source = nullptr;
    if (element->tag() == MARKUP_NAME_LINK &&
        radiant_html_has_token(element->get_attribute("rel"), "stylesheet")) {
        source = element->get_attribute("href");
    } else if (element->tag() == MARKUP_NAME_IMG && radiant_image_is_eager(element)) {
        // parsed markup can have queued bytes without a scripted image request record.
        selected.reset(selected_image_source(doc, element));
        source = selected.get();
    }
    if (!source || !*source) return false;
    lam::Temp<char> absolute(resolve_url(source, doc));
    return absolute && pending_document_resource(doc, absolute.get());
}

static bool prefetch_selected_css_resources(DomNode* node, void* context) {
    if (!node || !node->is_element() || !radiant_document_resource_is_active(node)) return true;
    CssResourcePrefetchContext* prefetch = (CssResourcePrefetchContext*)context;
    prefetch->element = node->as_element();
    if (prefetch->check_load_blockers) {
        if (prefetch->pending || element_has_pending_load_resource(prefetch->doc, prefetch->element)) {
            prefetch->pending = true;
            return false;
        }
        // display:none subtrees and display:contents boxes do not request backgrounds.
        if (!resource_element_can_form_box(node)) return true;
    }
    prefetch->selected_style = prefetch->element->specified_style;
    style_tree_foreach(prefetch->selected_style, prefetch_selected_css_property, context);
    for (unsigned kind = 0; kind < PSEUDO_STYLE_COUNT; kind++) {
        if (prefetch->check_load_blockers &&
            ((kind == PSEUDO_STYLE_BEFORE && !dom_element_has_before_content(prefetch->element)) ||
             (kind == PSEUDO_STYLE_AFTER && !dom_element_has_after_content(prefetch->element)))) continue;
        prefetch->selected_style = prefetch->element->pseudo_style((PseudoStyleKind)kind);
        style_tree_foreach(prefetch->selected_style, prefetch_selected_css_property, context);
    }
    return true;
}

bool radiant_document_has_pending_load_resources(DomDocument* doc) {
    if (!doc || !doc->resource_manager) return false;
    if (radiant_document_has_pending_image_load_blockers(doc)) return true;
    // reuse selected-value resolution, including var() and stylesheet-relative URLs.
    CssResourcePrefetchContext context = {doc};
    context.check_load_blockers = true;
    view_geometry_walk_dom_tree(doc->root, prefetch_selected_css_resources, &context);
    return context.pending;
}

void radiant_prefetch_stylesheet_resources(DomDocument* doc, DomNode* root) {
    if (!doc || !doc->root || !root) return;
    // unmatched and inactive rules do not consume a page's finite resource identities.
    CssResourcePrefetchContext context = {doc};
    view_geometry_walk_dom_tree(root, prefetch_selected_css_resources, &context);
    if (context.queued > 0)
        log_info("[PREFETCH] queued %d selected CSS declaration resources", context.queued);
}

void radiant_prefetch_document_stylesheet_resources(DomDocument* doc) {
    if (doc) radiant_prefetch_stylesheet_resources(doc, doc->root);
}

static bool prefetch_inline_style_resource_urls(DomNode* node, void* context) {
    if (!node || !node->is_element() || !radiant_document_resource_is_active(node)) return true;
    CssResourcePrefetchContext* prefetch = (CssResourcePrefetchContext*)context;
    DomElement* element = node->as_element();
    CssRule* rule = dom_element_inline_declaration_block(element);
    size_t count = rule ? rule->data.style_rule.declaration_count : 0;
    CssDeclaration** declarations = rule ? rule->data.style_rule.declarations : nullptr;
    if (!rule) {
        // untouched HTML attributes have no CSSOM declaration block; parse them in traversal-owned scratch.
        const char* text = dom_element_get_inline_style(element);
        if (!text || !*text) return true;
        if (!prefetch->inline_parse_pool) prefetch->inline_parse_pool = pool_create();
        if (!prefetch->inline_parse_pool) return true;
        declarations = css_parse_declaration_list_text_mode(text, strlen(text),
            prefetch->inline_parse_pool, &count, dom_element_uses_quirks_css(element));
    }
    for (size_t index = 0; index < count; index++) {
        CssDeclaration* declaration = declarations[index];
        if (declaration) prefetch_css_urls(*prefetch, declaration->value);
    }
    return true;
}

static void discover_media_callback(DomElement* media, void* context) {
    const char* poster = media->tag() == MARKUP_NAME_VIDEO ? media->get_attribute("poster") : nullptr;
    // posters and playable bytes retain their independent owners and admission policies.
    if (poster && *poster) queue_resolved_http_resource((DomDocument*)context,
        poster, RESOURCE_PREFETCH, PRIORITY_NORMAL, nullptr);
    // prepare eligible source requests before the snapshot wait, not during its first layout.
    radiant_media_prepare(media);
}

static void discover_document_media_resources(DomDocument* doc) {
    find_elements_by_selector(doc->root, "video", discover_media_callback, doc);
    find_elements_by_selector(doc->root, "audio", discover_media_callback, doc);
}

static void discover_document_image_resources(DomDocument* doc, bool snapshot) {
    radiant_prefetch_document_stylesheet_resources(doc);
    // uncommitted inline edits still need their bytes before the next layout.
    CssResourcePrefetchContext inline_resources = {doc};
    view_geometry_walk_dom_tree(doc->root, prefetch_inline_style_resource_urls, &inline_resources);
    if (inline_resources.queued > 0)
        log_info("[PREFETCH] queued %d inline CSS declaration resources", inline_resources.queued);
    // Startup admits eager HTML images. Snapshot preparation can also need lazy bytes.
    find_elements_by_selector(doc->root, "img",
        snapshot ? prefetch_snapshot_img_callback : prefetch_eager_img_callback, doc);
    find_elements_by_selector(doc->root, "use", discover_use_callback, doc);
    discover_document_media_resources(doc);
}

static int snapshot_resource_wait_timeout_ms() {
    const char* env = getenv("RADIANT_LAYOUT_RESOURCE_TIMEOUT_MS");
    if (env && env[0]) {
        char* end = nullptr;
        long parsed = strtol(env, &end, 10);
        if (end != env && parsed >= 0) {
            if (parsed > 5000) return 5000;
            return (int)parsed; // INT_CAST_OK: bounded millisecond timeout.
        }
    }
    return 1000;
}

void radiant_prepare_snapshot_resources(UiContext* ui, DomDocument* doc) {
    if (!ui || !doc) return;
    // ordinary images and posters also bootstrap a local document's network manager.
    if (!doc->resource_manager) discover_document_image_resources(doc, true);
    if (!doc->resource_manager) return;
    resource_manager_set_ui_context(doc->resource_manager, ui);
    radiant_discover_document_font_resources(doc);
    // network-managed layout only reads ready bytes, so ordinary image requests
    // must enter the scheduler here even when no interactive window is created.
    discover_document_image_resources(doc, true);
    uint64_t start_ms = time_now_ms();
    uint64_t timeout_ms = (uint64_t)snapshot_resource_wait_timeout_ms();
    auto settle_completions = [&]() -> bool {
        RadiantScriptLoopTurn turn = {};
        if (!radiant_script_loop_begin(ui, doc, &turn)) return true;
        resource_manager_flush_layout_updates(doc->resource_manager);
        // completed bytes must reach the retained image state and its callbacks before export (D10.1.7).
        bool pending = dom_document_has_pending_work(doc);
        if (turn.active) radiant_script_loop_pump(&turn, false, -1, 0.0, 0);
        radiant_script_loop_end(&turn);
        return pending;
    };
    bool pending = settle_completions();
    while (time_elapsed_ms_since(start_ms) < timeout_ms &&
           (!resource_manager_is_fully_loaded(doc->resource_manager) || pending)) {
        uv_sleep(10);
        pending = settle_completions();
    }
    settle_completions();
    int total = 0, completed = 0, failed = 0;
    resource_manager_get_stats(doc->resource_manager, &total, &completed, &failed);
    log_info("snapshot-resources: total=%d completed=%d failed=%d waited=%llums",
        total, completed, failed, (unsigned long long)time_elapsed_ms_since(start_ms));
}

// Discover and queue all network resources in a document
void radiant_discover_document_resources(DomDocument* doc) {
    if (!doc || !doc->root) return;
    // a newly connected stylesheet can establish a local document's first manager.
    find_elements_by_selector(doc->root, "link", discover_link_callback, doc);
    if (!doc->resource_manager) return;

    log_debug("network: discovering document resources");

    discover_document_image_resources(doc, false);

    // Find all <script src="...">
    find_elements_by_selector(doc->root, "script", discover_script_callback, doc);

    discover_document_font_resources(doc, true);

    // Process cache hits immediately on the main thread so first layout can
    // see cached CSS/images even when no async wait loop runs.
    resource_manager_flush_layout_updates(doc->resource_manager);

    log_debug("network: resource discovery complete");
}

// Check if document is fully loaded
int radiant_is_document_loaded(DomDocument* doc) {
    if (!doc || !doc->resource_manager) {
        return 1; // No network support = consider loaded
    }

    return resource_manager_is_fully_loaded(doc->resource_manager) ? 1 : 0;
}

// Get document load progress
float radiant_get_document_progress(DomDocument* doc) {
    if (!doc || !doc->resource_manager) {
        return 1.0f; // No network support = 100% loaded
    }

    return resource_manager_get_load_progress(doc->resource_manager);
}

// Cleanup network support
void radiant_cleanup_network_support(DomDocument* doc) {
    if (!doc || !doc->resource_manager) {
        return;
    }

    log_debug("network: cleaning up network support");

    destroy_document_network_support(doc);
}
