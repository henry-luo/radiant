#include <gtest/gtest.h>
#include "radiant/radiant.hpp"
#include "radiant/layout.hpp"
#include "radiant/tagged.hpp"
#include "radiant/view.hpp"
#include "radiant/render.hpp"
#include "radiant/event_hit_test.hpp"
#include "radiant_render_test_utils.hpp"
#include "radiant/event.hpp"
#include "radiant/dom_backed_tree.hpp"
#include "lambda/input/css/dom_lifecycle.hpp"
#include "test_native_input_document.hpp"
#include "radiant/scroll_request.hpp"
#include "radiant/network_integration.h"
#include "lambda/input/input.hpp"
#include "lambda/network/enhanced_file_cache.h"
#include "lambda/network/network_resource_manager.h"
#include "lambda/network/cookie_jar.h"
#include "lambda/input/css/css_engine.hpp"
#include "lambda/io/image_io.h"
#include "lib/file.h"
#include "lib/mem.h"
#include "lib/strbuf.h"
#include "lib/host_paths.h"
#include "lib/url.h"
#ifdef __APPLE__
#include <pthread.h>
#endif

TEST(BlockPropertyStorageTest, DefaultsAndListWritesKeepRareStorageLazy) {
    Pool* pool = pool_create();
    ASSERT_NE(pool, nullptr);
    BlockProp block = BLOCK_PROP_DEFAULT;
    block.set_ext(pool, &BlockPropExt::tab_size, 8.0f);
    block.set_ext(pool, &BlockPropExt::given_width_fit_content_percent, NAN);
    block.set_flow(pool, &BlockFlowOutput::vertical_geometry_published, false);
    EXPECT_EQ(block.ext.get(), nullptr);

    BlockListProp* list = block.ensure_list(pool);
    EXPECT_NE(list, nullptr);
    if (list) list->list_style_type = CSS_VALUE_DISC;
    EXPECT_EQ(block.ext.get(), nullptr);

    block.set_ext(pool, &BlockPropExt::text_indent, 12.0f);
    EXPECT_FLOAT_EQ(block.rare().text_indent, 12.0f);
    EXPECT_EQ(block.list_props.get(), list);
    EXPECT_TRUE(isnan(block.rare().given_width_fit_content_percent));

    release_block_prop_groups(&block, pool);
    EXPECT_EQ(block.ext.get(), nullptr);
    EXPECT_EQ(block.list_props.get(), nullptr);
    EXPECT_FLOAT_EQ(block.rare().text_indent, 0.0f);
    pool_destroy(pool);
}

TEST(LayoutCacheTest, ZeroDimensionsRemainDistinctFromAutoCacheKeys) {
    ViewBlock block = {};
    BlockProp parent_blk = {};
    block.blk = lam::view_prop(&parent_blk);
    AvailableSpace space = AvailableSpace::make_indefinite();
    radiant::LayoutCache cache = {};
    radiant::layout_cache_init(&cache);
    for (bool horizontal : {true, false}) {
        SCOPED_TRACE(horizontal ? "width" : "height");
        parent_blk.given_width = horizontal ? 0.0f : -1.0f;
        parent_blk.given_height = horizontal ? -1.0f : 0.0f;
        radiant::KnownDimensions zero = radiant::layout_known_dimensions_from_block(&block);
        EXPECT_EQ(isnan(zero.width), !horizontal);
        EXPECT_EQ(isnan(zero.height), horizontal);
        EXPECT_FLOAT_EQ(horizontal ? zero.width : zero.height, 0.0f);
        radiant::layout_cache_store(&cache, zero, space,
            radiant::size_f(0.0f, 0.0f));
        parent_blk.given_width = parent_blk.given_height = -1.0f;
        radiant::KnownDimensions automatic = radiant::layout_known_dimensions_from_block(&block);
        EXPECT_TRUE(isnan(automatic.width));
        EXPECT_TRUE(isnan(automatic.height));
        radiant::SizeF result = {};
        EXPECT_FALSE(radiant::layout_cache_get(&cache, automatic, space,
            &result));
        EXPECT_TRUE(radiant::layout_cache_get(&cache, zero, space,
            &result));
        radiant::layout_cache_init(&cache);
    }
}

TEST(LayoutCacheTest, EmptyEntryIsDistinctFromAnUnconstrainedMeasurement) {
    radiant::LayoutCache cache = {};
    radiant::layout_cache_init(&cache);
    const auto known = radiant::known_dimensions_none();
    const auto space = AvailableSpace::make_min_content();
    radiant::SizeF result = {};
    EXPECT_FALSE(radiant::CacheEntry{}.key.is_valid());

    radiant::layout_cache_store(&cache, known, space, {20.0f, 10.0f});
    ASSERT_TRUE(radiant::layout_cache_get(&cache, known, space, &result));
    EXPECT_FLOAT_EQ(result.width, 20.0f);
    EXPECT_FLOAT_EQ(result.height, 10.0f);

    radiant::CacheEntry* entry = radiant::layout_cache_find_measurement(&cache, known, space);
    ASSERT_NE(entry, nullptr);
    entry->key.invalidate();
    EXPECT_FALSE(radiant::layout_cache_get(&cache, known, space, &result));
}

TEST(LayoutCacheTest, RetainsFourConstraintKeysAndEvictsOldestInsertion) {
    radiant::LayoutCache cache = {};
    radiant::layout_cache_init(&cache);
    const AvailableSpace space = AvailableSpace::make_indefinite();
    const float widths[] = {20.0f, 40.0f, 60.0f, 80.0f};
    for (float width : widths) {
        radiant::layout_cache_store(&cache, {width, NAN}, space, {width, 10.0f});
    }
    radiant::layout_cache_store(&cache, {40.0f, NAN}, space, {40.0f, 15.0f});
    radiant::SizeF result = {};
    for (float width : widths) {
        ASSERT_TRUE(radiant::layout_cache_get(&cache, {width, NAN}, space, &result));
        EXPECT_FLOAT_EQ(result.width, width);
        EXPECT_FLOAT_EQ(result.height, width == 40.0f ? 15.0f : 10.0f);
    }

    radiant::layout_cache_store(&cache, {100.0f, NAN}, space, {100.0f, 10.0f});
    EXPECT_FALSE(radiant::layout_cache_get(&cache, {20.0f, NAN}, space, &result));
    for (float width : {40.0f, 60.0f, 80.0f, 100.0f}) {
        EXPECT_TRUE(radiant::layout_cache_get(&cache, {width, NAN}, space, &result));
    }
}

TEST(DocumentEpochTest, MutationWrapSkipsUnstampedValue) {
    DomDocument document;
    document.mutation_epoch = DOM_MUTATION_EPOCH_UNSTAMPED - 1;
    document.advance_mutation_epoch();
    EXPECT_EQ(dom_mutation_epoch(&document), 0u);
    document.advance_mutation_epoch();
    EXPECT_EQ(dom_mutation_epoch(&document), 1u);
}

TEST(NativeEditingWithoutScriptHost, FormDirectoryIsLazyAndReclaimedBeforeLayout) {
    NativeInputDocument fixture;
    DomDocument* document = fixture.document;
    ASSERT_NE(document, nullptr);
    DomElement* host = dom_create_backed_element_identity(document, "div", nullptr, false);
    DomElement* control = dom_create_backed_element_identity(document, "input", nullptr, false);
    ASSERT_TRUE(host && control);
    document->root = lam::up(host);
    ASSERT_TRUE(host->DomNode::append_child(control));
    EXPECT_FALSE(host->ext);
    EXPECT_FALSE(control->ext);
    EXPECT_FALSE(document->view_tree);

    FormControlProp* form = tc_get_or_create_form(control);
    ASSERT_NE(form, nullptr);
    EXPECT_TRUE(form->heap_allocated);
    EXPECT_EQ(control->form_control(), form);
    EXPECT_EQ(tc_get_or_create_form(control), form);
    ASSERT_TRUE(control->ext);
    EXPECT_FALSE(control->ext->tb);
    EXPECT_FALSE(control->ext->transform);
    EXPECT_FALSE(control->ext->pseudo);

    form_control_release_prop(control);
    EXPECT_FALSE(control->ext);
    ASSERT_NE(tc_get_or_create_form(control), nullptr);
    DomNodeRef detached = dom_node_ref(control);
    ASSERT_TRUE(host->remove_child(control));
    ASSERT_EQ(dom_retire_sweep(document), 1u);
    EXPECT_EQ(dom_node_ref_validate(document, detached), nullptr);
}

TEST(NetworkResourcePriority, DiscoveryHonorsHintsAndPromotesSharedRequests) {
    ASSERT_EQ(file_ensure_dir("temp"), 0);
    struct CacheGuard {
        EnhancedFileCache* value = enhanced_cache_create(
            "temp/radiant_priority_cache", 1024 * 1024, 32);
        ~CacheGuard() { if (value) enhanced_cache_destroy(value); }
    } cache;
    ASSERT_NE(cache.value, nullptr);
    NativeInputDocument fixture;
    DomDocument* document = fixture.document;
    ASSERT_NE(document, nullptr);
    document->url = lam::own(url_parse("https://priority.example.test/"));
    DomElement* root = dom_create_backed_element_identity(document, "html", nullptr, false);
    ASSERT_NE(root, nullptr);
    document->root = lam::up(root);
    struct Case {
        const char* tag;
        const char* hint;
        const char* modifier;
        ResourceType type;
        ResourcePriority expected;
    };
    const Case cases[] = {
        {"img", "HiGh", nullptr, RESOURCE_IMAGE, PRIORITY_HIGH},
        {"img", "LOW", nullptr, RESOURCE_IMAGE, PRIORITY_LOW},
        {"img", "auto", nullptr, RESOURCE_IMAGE, PRIORITY_NORMAL},
        {"img", " high ", nullptr, RESOURCE_IMAGE, PRIORITY_NORMAL},
        {"img", nullptr, nullptr, RESOURCE_IMAGE, PRIORITY_NORMAL},
        {"link", "high", "image", RESOURCE_IMAGE, PRIORITY_HIGH},
        {"link", "low", "image", RESOURCE_IMAGE, PRIORITY_LOW},
        {"link", "high", "style", RESOURCE_CSS, PRIORITY_CRITICAL},
        {"link", "low", "style", RESOURCE_CSS, PRIORITY_NORMAL},
        {"link", nullptr, "style", RESOURCE_CSS, PRIORITY_HIGH},
        {"link", "high", "stylesheet", RESOURCE_CSS, PRIORITY_CRITICAL},
        {"link", "low", "stylesheet", RESOURCE_CSS, PRIORITY_NORMAL},
        {"link", "low", "font", RESOURCE_FONT, PRIORITY_NORMAL},
        {"script", "high", "async", RESOURCE_SCRIPT, PRIORITY_HIGH},
        {"script", "low", "defer", RESOURCE_SCRIPT, PRIORITY_LOW},
        {"script", "low", nullptr, RESOURCE_SCRIPT, PRIORITY_NORMAL},
        {"script", nullptr, nullptr, RESOURCE_SCRIPT, PRIORITY_HIGH},
        {"script", nullptr, "module", RESOURCE_SCRIPT, PRIORITY_NORMAL}
    };
    for (size_t index = 0; index < sizeof(cases) / sizeof(cases[0]); index++) {
        const Case& entry = cases[index];
        DomElement* element = dom_create_backed_element_identity(document, entry.tag, nullptr, false);
        ASSERT_NE(element, nullptr);
        char reference[80];
        snprintf(reference, sizeof(reference), "https://priority.example.test/resource%zu", index);
        const char* content = entry.type == RESOURCE_IMAGE
            ? "<svg xmlns='http://www.w3.org/2000/svg' width='1' height='1'/>" : "/* cached */";
        lam::Temp<char> stored(enhanced_cache_store(cache.value, reference, content, strlen(content), nullptr));
        ASSERT_NE(stored.get(), nullptr);
        ASSERT_TRUE(element->set_attribute(entry.tag[0] == 'l' ? "href" : "src", reference));
        if (entry.hint) ASSERT_TRUE(element->set_attribute("fetchpriority", entry.hint));
        if (entry.tag[0] == 'l') {
            ASSERT_TRUE(element->set_attribute("rel",
                strcmp(entry.modifier, "stylesheet") == 0 ? "stylesheet" : "preload"));
            if (strcmp(entry.modifier, "stylesheet") != 0)
                ASSERT_TRUE(element->set_attribute("as", entry.modifier));
        } else if (entry.modifier) {
            ASSERT_TRUE(element->set_attribute(strcmp(entry.modifier, "module") == 0
                ? "type" : entry.modifier, entry.modifier));
        }
        ASSERT_TRUE(root->DomNode::append_child(element));
    }
    ASSERT_EQ(radiant_init_network_support(document, nullptr, cache.value), 0);
    radiant_discover_document_resources(document);
    NetworkResource* promoted = nullptr;
    for (size_t index = 0; index < sizeof(cases) / sizeof(cases[0]); index++) {
        SCOPED_TRACE(index);
        char reference[80];
        snprintf(reference, sizeof(reference), "https://priority.example.test/resource%zu", index);
        NetworkResource* resource = resource_manager_find(document->resource_manager, reference);
        ASSERT_NE(resource, nullptr);
        EXPECT_EQ(resource->state, STATE_CACHED);
        EXPECT_EQ(resource->priority, cases[index].expected);
        if (index == 1) promoted = resource;
    }
    EXPECT_EQ(resource_manager_find(document->resource_manager,
        "https://priority.example.test/absent"), nullptr);
    UiContext ui = {};
    ui.headless = true;
    ui.async_script_navigation = true;
    ui.document = lam::up(document);
    radiant_request_live_image(document, &ui, "https://priority.example.test/resource1");
    EXPECT_EQ(promoted->priority, PRIORITY_LOW);
    const char* dynamic_url = "https://priority.example.test/dynamic.svg";
    const char* svg = "<svg xmlns='http://www.w3.org/2000/svg' width='1' height='1'/>";
    lam::Temp<char> stored(enhanced_cache_store(cache.value, dynamic_url, svg, strlen(svg), nullptr));
    ASSERT_NE(stored.get(), nullptr);
    DomElement* dynamic = dom_create_backed_element_identity(document, "img", nullptr, false);
    ASSERT_NE(dynamic, nullptr);
    ASSERT_TRUE(dynamic->set_attribute("fetchpriority", "low"));
    radiant_request_live_image(document, &ui, dynamic_url, dynamic);
    NetworkResource* dynamic_resource = resource_manager_find(document->resource_manager, dynamic_url);
    ASSERT_NE(dynamic_resource, nullptr);
    EXPECT_EQ(dynamic_resource->priority, PRIORITY_LOW);
    radiant_request_live_image(document, &ui, dynamic_url);
    EXPECT_EQ(dynamic_resource->priority, PRIORITY_LOW);
    ASSERT_TRUE(dynamic->set_attribute("fetchpriority", "high"));
    radiant_request_live_image(document, &ui, dynamic_url, dynamic);
    EXPECT_EQ(resource_manager_find(document->resource_manager, dynamic_url), dynamic_resource);
    EXPECT_EQ(dynamic_resource->priority, PRIORITY_HIGH);
    resource_manager_set_ui_context(document->resource_manager, nullptr);
    DomElement* urgent = dom_create_backed_element_identity(document, "img", nullptr, false);
    ASSERT_NE(urgent, nullptr);
    ASSERT_TRUE(urgent->set_attribute("src", "https://priority.example.test/resource1"));
    ASSERT_TRUE(urgent->set_attribute("fetchpriority", "high"));
    ASSERT_TRUE(root->DomNode::append_child(urgent));
    int initial_count = document->resource_manager->total_resources;
    radiant_discover_document_resources(document);
    EXPECT_EQ(document->resource_manager->total_resources, initial_count);
    EXPECT_EQ(promoted->priority, PRIORITY_HIGH);
}

class DynamicLayoutTest : public ::testing::Test {
protected:
    UiContext ui = {};
    DomDocument* document = nullptr;

    void SetUp() override {
        ASSERT_EQ(file_ensure_dir("temp"), 0);
        ASSERT_EQ(ui_context_init(&ui, true, 1.0f), 0);
        ui.viewport_width = 1200;
        ui.viewport_height = 800;
    }

    void TearDown() override {
        ui.document = nullptr;
        if (document) free_document(document);
        EXPECT_TRUE(ui_context_cleanup(&ui));
        InputManager::destroy_global();
    }

    void load_before_layout(const char* source) {
        ASSERT_EQ(write_text_file_atomic("temp/radiant_dynamic_layout.html", source), 0);
        char* path = file_realpath("temp/radiant_dynamic_layout.html");
        ASSERT_NE(path, nullptr);
        char* url = url_from_local_path(path);
        mem_free(path);
        ASSERT_NE(url, nullptr);
        document = load_html_doc(nullptr, url, 1200, 800);
        mem_free(url);
        ASSERT_NE(document, nullptr);
        ui.document = lam::up(document);
    }

    void load(const char* source) {
        ASSERT_NO_FATAL_FAILURE(load_before_layout(source));
        layout_html_doc(&ui, document, false);
    }

    DomElement* element(const char* id) {
        return dom_find_element_by_id(document->root, id);
    }

    struct InlineAnchor { const char* id; float x; };

    template<size_t N>
    void check_inline_anchors(const InlineAnchor (&anchors)[N]) {
        for (bool retained : {false, true}) {
            layout_html_doc(&ui, document, retained);
            for (const InlineAnchor& anchor : anchors) {
                SCOPED_TRACE(anchor.id);
                DomElement* child = element(anchor.id);
                ASSERT_NE(child, nullptr);
                float x = 0.0f, y = 0.0f;
                view_get_layout_position(child, nullptr, &x, &y);
                EXPECT_FLOAT_EQ(x, anchor.x);
            }
        }
    }

    void apply_focus_visible(DomElement* element) {
        DocState* state = radiant_document_ensure_state(document, "test focus outline");
        ASSERT_NE(state, nullptr);
        state_set_bool(state, element, STATE_FOCUS_VISIBLE, true);
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
    }

    DomNode* hit_at(float x, float y) {
        EventContext context = {};
        context.ui_context = &ui;
        context.target_document = document;
        context.event.type = RDT_EVENT_MOUSE_MOVE;
        context.event.mouse_position.x = context.viewport_pointer_x = x;
        context.event.mouse_position.y = context.viewport_pointer_y = y;
        target_html_doc(&context, document->view_tree);
        return context.target;
    }

    void check_alignment(bool flipped) {
        for (int i = 0; i < 16; i++) {
            char id[24];
            snprintf(id, sizeof(id), "child%d", i);
            DomElement* child = element(id);
            ASSERT_NE(child, nullptr);
            ASSERT_NE(child->blk, nullptr);
            bool parent_rtl = (i % 4 >= 2) != flipped;
            bool right = i < 8 ? (i >= 4) != parent_rtl : i >= 12;
            SCOPED_TRACE(id);
            EXPECT_EQ(child->block()->text_align, right ? CSS_VALUE_RIGHT : CSS_VALUE_LEFT);
            DomNode* text = child->first_child;
            ASSERT_NE(text, nullptr);
            EXPECT_GT(text->width, 0.0f);
            EXPECT_NEAR(text->x, right ? child->width - text->width : 0.0f, 1.0f);
        }
    }

    void load_alignment_matrix(const char* child_class, const char* parent_width) {
        StrBuf* html = strbuf_create("<!doctype html><style>"
            ".start{text-align:start}.end{text-align:end}.left{text-align:left}"
            ".right{text-align:right}.match{text-align:match-parent}.center{text-align:center}"
            "</style><body>");
        const char* align[] = {"start", "end", "left", "right"};
        for (int i = 0; i < 16; i++) {
            strbuf_append_format(html,
                "<div id='parent%d' class='%s' dir='%s' style='%s'>"
                "<div id='child%d' class='%s' dir='%s'>Text</div></div>",
                i, align[i / 4], i % 4 >= 2 ? "rtl" : "ltr", parent_width,
                i, child_class, i % 2 ? "rtl" : "ltr");
        }
        load(html->str);
        strbuf_free(html);
    }

    void load_nested_flex_toolbar(const char* outer_wrap, const char* inner_wrap) {
        StrBuf* html = strbuf_create("<!doctype html><style>"
            "html,body{margin:0}"
            "#app{width:1400px;height:960px;display:flex;flex-direction:column}"
            "#bar{display:flex;align-items:center;gap:10px;padding:8px;flex-wrap:");
        strbuf_append_str(html, outer_wrap);
        strbuf_append_str(html, "}.group{display:flex;align-items:center;gap:4px}"
            ".wrap{max-width:420px;flex-wrap:");
        strbuf_append_str(html, inner_wrap);
        strbuf_append_str(html, "}.group span{display:inline-block;width:90px;height:24px}"
            "#stage{flex:1;overflow:hidden}#status{height:28px}"
            "</style><div id='app'><div id='bar'>");
        const int counts[] = {4, 7, 3, 4};
        for (int group = 0; group < 4; group++) {
            strbuf_append_str(html, group == 1 ? "<div class='group wrap'>" : "<div class='group'>");
            for (int child = 0; child < counts[group]; child++)
                strbuf_append_str(html, "<span></span>");
            strbuf_append_str(html, "</div>");
        }
        strbuf_append_str(html, "</div><main id='stage'></main><footer id='status'></footer></div>");
        load(html->str);
        strbuf_free(html);
    }

    void check_flex_toolbar(float toolbar_height) {
        DomElement* toolbar = element("bar");
        DomElement* stage = element("stage");
        DomElement* status = element("status");
        ASSERT_NE(toolbar, nullptr);
        ASSERT_NE(stage, nullptr);
        ASSERT_NE(status, nullptr);
        EXPECT_FLOAT_EQ(toolbar->height, toolbar_height);
        EXPECT_FLOAT_EQ(stage->y, toolbar_height);
        EXPECT_FLOAT_EQ(stage->height, 960.0f - toolbar_height - 28.0f);
        EXPECT_FLOAT_EQ(status->y, 932.0f);
        EXPECT_FLOAT_EQ(status->height, 28.0f);
    }
};

TEST_F(DynamicLayoutTest, AnchorDefaultsFollowHrefPresenceInsideAndOutsideRuby) {
    load("<!doctype html><body style='cursor:crosshair;color:red'>"
         "<a id=target name=target>T</a><a id=empty href=''>L</a>"
         "<a id=styled style='text-decoration:underline;cursor:auto'>A</a>"
         "<ruby>X<rt><a id=floating style='float:right'>&nbsp;</a>Y</rt></ruby>");
    auto check = [&](const char* id, bool link) {
        SCOPED_TRACE(id);
        DomElement* anchor = element(id);
        ASSERT_NE(anchor, nullptr);
        EXPECT_EQ(anchor->inl()->cursor, link ? CSS_VALUE_POINTER : CSS_VALUE_CROSSHAIR);
        EXPECT_EQ(anchor->font && anchor->fontp()->text_deco == CSS_VALUE_UNDERLINE, link);
        EXPECT_EQ(anchor->inl()->has_color && anchor->inl()->color.b == 255, link);
    };
    check("target", false);
    check("floating", false);
    check("empty", true);
    EXPECT_EQ(element("styled")->inl()->cursor, CSS_VALUE_AUTO);
    EXPECT_EQ(element("styled")->fontp()->text_deco, CSS_VALUE_UNDERLINE);
    ASSERT_TRUE(element("target")->set_attribute("href", "#target"));
    ASSERT_TRUE(element("empty")->remove_attribute("href"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    check("target", true);
    check("empty", false);
}

TEST_F(DynamicLayoutTest, RubyAnnotationDefaultsFollowTheHtmlParent) {
    load("<!doctype html><body style='font-size:24px'>"
         "<ruby id='container'>B<rt id='reading'>A</rt></ruby>"
         "<div id='other'><rt id='standalone'>A</rt></div>"
         "<ruby>B<rt id='override' style='font-size:15px'>A</rt></ruby>"
         "<div><span id='custom' style='display:ruby-text'>A</span></div>"
         "<div id='block' style='display:block ruby'>B</div>");
    for (const char* id : {"reading", "standalone", "override", "custom"}) {
        DomElement* node = element(id);
        ASSERT_NE(node, nullptr) << id;
        ASSERT_NE(node->fontp(), nullptr) << id;
        EXPECT_EQ(layout_resolved_display(node).inner,
            node == element("standalone") ? CSS_VALUE_FLOW : CSS_VALUE_RUBY_TEXT) << id;
    }
    struct DisplayCase { const char* id; const char* display; } displays[] = {
        {"container", "ruby"}, {"block", "block ruby"}, {"standalone", "inline"},
        {"reading", "ruby-text"}, {"custom", "ruby-text"}
    };
    for (const DisplayCase& entry : displays) {
        char value[32];
        ASSERT_TRUE(css_prop_serialize_computed(element(entry.id), CSS_PROPERTY_DISPLAY, 0, value, sizeof(value)));
        EXPECT_STREQ(value, entry.display) << entry.id;
    }
    EXPECT_FLOAT_EQ(element("reading")->fontp()->font_size, 12.0f);
    EXPECT_FLOAT_EQ(element("standalone")->fontp()->font_size, 24.0f);
    EXPECT_FLOAT_EQ(element("override")->fontp()->font_size, 15.0f);
    EXPECT_FLOAT_EQ(element("custom")->fontp()->font_size, 24.0f);

    DomElement* reading = element("reading");
    for (const char* parent : {"other", "container"}) {
        ASSERT_TRUE(reading->parent->as_element()->remove_child(reading));
        ASSERT_TRUE(element(parent)->append_child(reading));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        bool paired = reading->parent == element("container");
        EXPECT_EQ(layout_resolved_display(reading).inner, paired ? CSS_VALUE_RUBY_TEXT : CSS_VALUE_FLOW);
        EXPECT_FLOAT_EQ(reading->fontp()->font_size, paired ? 12.0f : 24.0f);
    }
}

TEST_F(DynamicLayoutTest, PositionedEmptyInlineUsesAlignedFirstFragment) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/3 Ahem}.anchor{position:relative}"
         "i{position:absolute;left:0;top:-1em}</style><body id='body'>"
         "<div>X<span class='anchor' id='plain'><i id='child'>X</i></span></div>"
         "<div>X<ruby class='anchor' id='ruby'><span><i id='nested'>X</i></span></ruby></div>");
    DomElement* body = element("body");
    ASSERT_NE(body, nullptr);
    struct Line { const char* style; float y; } lines[] = {
        {"line-height:3", 20.0f}, {"line-height:1", 0.0f}, {"line-height:3", 20.0f}
    };
    struct Pair { const char* child; const char* anchor; } pairs[] = {
        {"child", "plain"}, {"nested", "ruby"}
    };
    for (const Line& line : lines) {
        ASSERT_TRUE(body->set_attribute("style", line.style));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        for (const Pair& pair : pairs) {
            DomElement* child = element(pair.child);
            DomElement* anchor = element(pair.anchor);
            ASSERT_NE(child, nullptr);
            ASSERT_NE(anchor, nullptr);
            float x = 0.0f, y = 0.0f;
            view_get_layout_position(child, nullptr, &x, &y);
            EXPECT_FLOAT_EQ(anchor->y, line.y) << pair.anchor;
            EXPECT_FLOAT_EQ(x, 20.0f);
            EXPECT_FLOAT_EQ(y, anchor->parent->y + anchor->y - 20.0f) << pair.child;
        }
    }
}

TEST_F(DynamicLayoutTest, RubyStaticInlinePositionsFollowTheAllocatedColumn) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/3 Ahem}a{position:absolute;width:5px;height:5px}"
         "i{display:inline-block;width:20px;height:20px}"
         "b{display:ruby-base;font:inherit}em{display:ruby-text;font:10px/1 Ahem}"
         "div,ruby{ruby-align:center;ruby-overhang:none}rt{font:10px/1 Ahem}</style>"
         "<div>A<ruby><a id=empty></a><rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby style='ruby-align:start'><a id=start></a><rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby><a id=before></a>X<a id=between></a>Y<a id=after></a><rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby><a id=left style='left:4px'></a><rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby><span style='display:ruby-base'><a id=nested></a></span><rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby><a id=margin style='margin:2px;top:1px'></a><rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby><i></i><a id=atom></a><rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby style='ruby-align:start'><i></i><a id=end></a><rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby><i></i><a id=mixed></a>X<rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby>X<a id=text></a><i></i><rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<b>X</b><a id=anonymous></a><em>XXXXXX</em><a id=outside></a>Z</div>"
         "<div>A<ruby><b>X</b><a id=wrapped></a><em>XXXXXX</em></ruby>Z</div>"
         "<div>A<ruby>X<rt>XXXXXX</rt><a id=tail></a></ruby>Z</div>");
    const InlineAnchor anchors[] = {{"empty", 50}, {"start", 20}, {"before", 20}, {"between", 50},
        {"after", 80}, {"left", 4}, {"nested", 50}, {"margin", 52}, {"tail", 80},
        {"atom", 80}, {"end", 80}, {"mixed", 50}, {"text", 50},
        {"anonymous", 80}, {"outside", 80}, {"wrapped", 80}};
    check_inline_anchors(anchors);
}

TEST_F(DynamicLayoutTest, RtlRubyStaticPositionsFollowTheVisualColumnAndResolvedRun) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/3 Ahem}a{position:absolute;width:5px;height:5px}"
         "div{position:relative;display:flow-root;width:300px;direction:rtl}"
         "i{display:inline-block;width:20px;height:20px}rt{font:10px/1 Ahem}"
         "ruby{ruby-align:center;ruby-overhang:none}.start{ruby-align:start}</style>"
         "<div>A<ruby><a id=empty></a><rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby class=start>X<a id=mid></a>Y<rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby>X<a id=left></a><i></i><rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby><i></i><a id=right></a>X<rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby><a id=before></a><i></i><a id=after></a><rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby>X<rt id=first>XXXXXX</rt><a id=next></a>Y<a id=end></a><rt id=second>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby style='direction:ltr'><a id=ltr></a>X<rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby>1<a id=number></a><rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby>X<a id=neutral></a><i></i><rt>------</rt></ruby>Z</div>"
         "<div>A<ruby>X<rt>XXXXXX</rt><a id=tail></a></ruby>Z</div>"
         "<div>A<ruby>X<a id=explicit style='right:4px'></a><rt>XXXXXX</rt></ruby>Z</div>");
    const InlineAnchor anchors[] = {{"empty", 245}, {"mid", 260}, {"left", 250}, {"right", 245},
        {"before", 275}, {"after", 215}, {"first", 220}, {"second", 160}, {"next", 215},
        {"end", 220}, {"tail", 215}, {"ltr", 220}, {"number", 235}, {"neutral", 255}, {"explicit", 291}};
    check_inline_anchors(anchors);
}

TEST_F(DynamicLayoutTest, RtlRubyStaticCursorCanFallBetweenRunsOfOneTextNode) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/3 Ahem}div{position:relative;width:300px;direction:rtl}"
         "a{position:absolute;width:5px;height:5px}rt{font:10px/1 Ahem}"
         "ruby{ruby-align:center;ruby-overhang:none}</style>"
         "<div>A<ruby>&#x5d0;X<a id=joined></a><rt>XXXXXX</rt></ruby>Z</div>"
         "<div>A<ruby>&#x5d0;<span>X</span><a id=split></a><rt>XXXXXX</rt></ruby>Z</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        // the fallback font's Hebrew advance varies by platform.
        EXPECT_GT(element("joined")->x, 220.0f);
        EXPECT_FLOAT_EQ(element("joined")->x, element("split")->x);
    }
}

TEST_F(DynamicLayoutTest, RubyStaticPositionsUseTheBaseLineAfterReadingGrowth) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/1 Ahem}div{position:relative;display:flow-root}"
         "a{position:absolute;width:5px;height:5px}rt{font:10px/1 Ahem}</style>"
         "<div>A<a id=pre></a><ruby><a id=empty></a><rt>XX</rt></ruby><a id=post></a>Z</div>"
         "<div>A<ruby>X<a id=center style='align-self:center'></a><rt>XX</rt></ruby>Z</div>"
         "<div>A<ruby style='ruby-position:under'>X<a id=end style='align-self:end'></a>"
         "<rt>XX</rt></ruby><a id=block style='display:block'></a>Z</div>"
         "<div style='padding-top:4px'>A<ruby><a id=pad style='margin:2px'></a>X<rt>XX</rt></ruby>Z</div>"
         "<div>Z<br>A<ruby><a id=next></a>X<rt>XX</rt></ruby>Z</div>"
         "<div>A<ruby><a id=top style='top:3px'></a>X<rt>XX</rt></ruby>Z</div>"
         "<div>A<ruby><a id=tall></a>X<rt>XX</rt></ruby>Z<span style='font:40px/1 Ahem'>B</span></div>"
         "<div>A<ruby>X<rt>XX</rt></ruby><a id=atom></a>Z"
         "<b style='display:inline-block;width:40px;height:40px'></b></div>"
         "<div id=first><ruby style='ruby-position:under'>X<rt>XX</rt></ruby>"
         "<a id=between></a><ruby>B<rt>C</rt></ruby></div>"
         "<div id=last><ruby>B<rt>C</rt></ruby><a id=middle style='align-self:center'></a>"
         "<ruby style='ruby-position:under'>X<rt>XX</rt></ruby></div>"
         "<div style='line-height:3'>A<ruby><a id=room></a>X<rt>XX</rt></ruby>Z</div>");
    struct Anchor { const char* id; float y; };
    const Anchor anchors[] = {{"pre", 10}, {"empty", 10}, {"post", 10}, {"center", 17.5f},
        {"end", 15}, {"block", 20}, {"pad", 12}, {"next", 30}, {"top", 3}, {"room", 0},
        {"tall", 0}, {"atom", 0}, {"between", 10}, {"middle", 17.5f}};
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("first")->height, 40.0f);
        EXPECT_FLOAT_EQ(element("last")->height, 40.0f);
        for (const Anchor& anchor : anchors) {
            SCOPED_TRACE(anchor.id);
            DomElement* child = element(anchor.id);
            ASSERT_NE(child, nullptr);
            EXPECT_FLOAT_EQ(child->y, anchor.y);
        }
    }
}

TEST_F(DynamicLayoutTest, EmptyNestedIsolateKeepsItsParagraphOrigin) {
    load("<!doctype html><style>body{margin:0;font:20px/2 sans-serif}"
         "span{unicode-bidi:isolate}rbc{display:ruby-base-container}</style>"
         "<div>prefix<ruby id='outer'><rbc id='inner'></rbc></ruby>X</div>"
         "<div>prefix<span id='plain'><span id='empty'></span></span>X</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_GT(element("outer")->x, 0.0f);
        EXPECT_FLOAT_EQ(element("inner")->x, element("outer")->x);
        EXPECT_FLOAT_EQ(element("inner")->width, 0.0f);
        EXPECT_GT(element("plain")->x, 0.0f);
        EXPECT_FLOAT_EQ(element("empty")->x, element("plain")->x);
        EXPECT_FLOAT_EQ(element("empty")->width, 0.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyCollapsedReadingKeepsItsColumnOriginAcrossRelayout) {
    load("<!doctype html><style>body{margin:0;font:24px/3 sans-serif}b{display:ruby-base}</style>"
         "<div>prefix<ruby><b>AB</b><b id='base'>C</b><rt>x</rt>"
         "<rt id='reading' style='visibility:collapse'>long reading</rt></ruby></div>"
         "<div><ruby><b>AB</b><rt id='same'>AB</rt></ruby></div>");
    DomElement* base = element("base");
    DomElement* reading = element("reading");
    DomElement* same = element("same");
    ASSERT_NE(base, nullptr);
    ASSERT_NE(reading, nullptr);
    ASSERT_NE(same, nullptr);
    for (bool collapsed : {true, false, true}) {
        ASSERT_TRUE(reading->set_attribute("style", collapsed ? "visibility:collapse" : "visibility:visible"));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        EXPECT_TRUE(same->ruby_annotation_hidden);
        EXPECT_FLOAT_EQ(same->width, 0.0f);
        EXPECT_FLOAT_EQ(same->height, 0.0f);
        EXPECT_EQ(view_visibility_is_hidden(reading->first_child), collapsed);
        EXPECT_TRUE(reading->is_inline());
        EXPECT_GT(base->x, 0.0f);
        EXPECT_FLOAT_EQ(reading->x, base->x);
        if (collapsed) {
            EXPECT_FLOAT_EQ(reading->width, 0.0f);
            EXPECT_FLOAT_EQ(reading->height, 0.0f);
            EXPECT_GE(reading->y, base->y);
        } else {
            EXPECT_GT(reading->width, 0.0f);
            EXPECT_GT(reading->height, 0.0f);
            EXPECT_LT(reading->y, base->y);
        }
    }
}

TEST_F(DynamicLayoutTest, RubyPreformattedBasesKeepTheirBlockFontAndMarginsAfterInlinification) {
    // plaintext consumes the remainder of the document, including closing markup.
    load("<!doctype html><style>body{margin:0}div{line-height:40px}b{display:inline-block;height:60px}</style>"
         "<div><b></b><ruby><pre id='p'></pre></ruby></div>"
         "<div><b></b><ruby><listing id='l'></listing></ruby></div>"
         "<div><b></b><ruby><xmp id='x'></xmp></ruby></div>"
         "<div><b></b><ruby><plaintext id='plain'>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        for (const char* id : {"p", "l", "x", "plain"}) {
            SCOPED_TRACE(id);
            DomElement* base = element(id);
            ASSERT_NE(base, nullptr);
            EXPECT_EQ(base->display.outer, CSS_VALUE_INLINE_BLOCK);
            ASSERT_NE(base->fontp(), nullptr);
            EXPECT_FLOAT_EQ(base->fontp()->font_size, 13);
            EXPECT_EQ(layout_html_ua_white_space(base), CSS_VALUE_PRE);
            EXPECT_FLOAT_EQ(base->height, 0);
            EXPECT_FLOAT_EQ(base->y, 47);
        }
    }
}

TEST_F(DynamicLayoutTest, RubyZeroFontReadingWithAtomicOverflowRetainsBaseHeight) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0}div{font:20px/0 Ahem}rt{font-size:0}i{display:inline-block;width:80px;height:50px}</style>"
         "<div id='row'><ruby>XX<rt id='reading'><i id='child'></i></rt></ruby></div>"
         "<div id='spaced' style='margin-top:8px'><ruby>XX<rt><i></i></rt></ruby></div>"
         "<div id='empty'><ruby>XX<rt></rt></ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("child")->height, 50);
        EXPECT_FLOAT_EQ(element("reading")->height, 0);
        EXPECT_FLOAT_EQ(element("row")->height, 20);
        EXPECT_FLOAT_EQ(element("spaced")->height, 12);
        EXPECT_FLOAT_EQ(element("empty")->height, 0);
    }
}

TEST_F(DynamicLayoutTest, RubyEmptyAndCollapsedLevelsKeepTheirSourceOrigin) {
    load("<!doctype html><style>body{margin:0;font:20px/3 sans-serif}"
         "i{display:ruby-text-container}rt{display:ruby-text}ruby{ruby-overhang:none}</style>"
         "<div>prefix<ruby id=emptyBase>A<i id=empty></i></ruby></div>"
         "<div>prefix<ruby id=base>A<i id=level><rt id=reading>long</rt></i></ruby></div>");
    DomElement* reading = element("reading");
    DomElement* level = element("level");
    DomElement* empty = element("empty");
    ASSERT_TRUE(reading && level && empty);
    for (bool collapse : {false, true, false}) {
        ASSERT_TRUE(reading->set_attribute("style", collapse ? "visibility:collapse" : "visibility:visible"));
        radiant_recascade_document(document);
        for (bool retained : {false, true}) {
            layout_html_doc(&ui, document, retained);
            EXPECT_GT(element("emptyBase")->x, 0.0f);
            EXPECT_TRUE(empty->is_inline());
            EXPECT_FLOAT_EQ(empty->x, element("emptyBase")->x);
            EXPECT_FLOAT_EQ(empty->width, 0.0f);
            EXPECT_FLOAT_EQ(empty->height, 0.0f);
            EXPECT_TRUE(level->is_inline());
            EXPECT_FLOAT_EQ(level->x, element("base")->x);
            EXPECT_FLOAT_EQ(level->width, reading->width);
            EXPECT_FLOAT_EQ(level->height, reading->height);
            EXPECT_EQ(level->width == 0.0f, collapse);
            EXPECT_EQ(reading->parent.get(), level);
        }
    }
}

TEST_F(DynamicLayoutTest, RubyOverhangUsesOnlyTheUnusedBaseEdgesBesideRealText) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/3 Ahem}</style>"
         "<div id='row'>X<ruby id='base'>A<rt id='reading'>1234</rt></ruby>X</div>"
         "<div>X <ruby id='between'>A<rt id='spacedReading'>1234</rt></ruby> <b id='following'>X</b></div>"
         "<div><ruby id='terminal'>A<rt>1234</rt></ruby> <br>X</div>"
         "<div>  <ruby id='alone'>A<rt>1234</rt></ruby>  </div>"
         "<div>X<ruby id='off' style='ruby-overhang:none'>A<rt>1234</rt></ruby>X</div>");
    for (bool allow : {true, false, true}) {
        ASSERT_TRUE(element("row")->set_attribute("style", allow ? "ruby-overhang:auto" : "ruby-overhang:none"));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        EXPECT_FLOAT_EQ(element("base")->x, 20);
        EXPECT_FLOAT_EQ(element("base")->width, allow ? 30 : 40);
        EXPECT_FLOAT_EQ(element("reading")->x, allow ? 15 : 20);
        EXPECT_FLOAT_EQ(element("reading")->width, 40);
        EXPECT_FLOAT_EQ(element("base")->next_sibling->x, allow ? 50 : 60);
        EXPECT_FLOAT_EQ(element("between")->width, 30);
        EXPECT_FLOAT_EQ(element("spacedReading")->x, 35);
        EXPECT_FLOAT_EQ(element("following")->x, 90);
        EXPECT_FLOAT_EQ(element("terminal")->width, 40);
        EXPECT_FLOAT_EQ(element("alone")->width, 40);
        EXPECT_FLOAT_EQ(element("off")->width, 40);
    }
}

TEST_F(DynamicLayoutTest, RubyOverhangRespectsInlineContextAndNeighborFont) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/3 Ahem}i{font-style:normal;font-size:8px}b{font-size:30px}</style>"
         "<div>X <span style='vertical-align:20px'><ruby id='lifted'>A<rt>1234</rt></ruby></span> Y</div>"
         "<div><span>X</span><ruby id='beside'>A<rt>1234</rt></ruby><span>Y</span></div>"
         "<div><i>X</i><ruby id='small'>A<rt>1234</rt></ruby><i>Y</i></div>"
         "<div><b>X </b><ruby id='large'>A<rt>1234</rt></ruby><b> Y</b></div>"
         "<div>X <span style='unicode-bidi:isolate'><ruby id='isolated'>A<rt>1234</rt></ruby></span> Y</div>"
         "<div>X<span style='display:inline-block'><ruby id='atomic'>A<rt>1234</rt></ruby></span>Y</div>"
         "<div><ruby id='one'>A<rt>1234</rt></ruby><ruby id='two'>B<rt>1234</rt></ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("lifted")->width, 30);
        EXPECT_FLOAT_EQ(element("beside")->width, 30);
        EXPECT_FLOAT_EQ(element("small")->width, 32);
        for (const char* id : {"large", "isolated", "atomic", "one", "two"})
            EXPECT_FLOAT_EQ(element(id)->width, 40) << id;
    }
}

TEST_F(DynamicLayoutTest, RubyOverhangUsesTheAnnotationContainerCascade) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/3 Ahem}rtc{display:ruby-text-container}"
         "rtc rt{display:ruby-text;font-size:10px}</style>"
         "<div>X<ruby id='base'>A<rtc id='level' style='ruby-overhang:none'><rt>1234</rt></rtc></ruby>X</div>"
         "<div>X<ruby id='parent' style='ruby-overhang:none'>A"
         "<rtc style='ruby-overhang:auto'><rt>1234</rt></rtc></ruby>X</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("base")->width, 40);
        EXPECT_FLOAT_EQ(element("parent")->width, 30);
    }
}

TEST_F(DynamicLayoutTest, RubyUnderSharesEndPaddingWithoutReducingBreakClearance) {
    load("<!doctype html><style>body{margin:0}aside{float:left;width:100px;height:100px}"
        "section{padding-bottom:50px;line-height:20px}ruby{ruby-position:under}"
        "b,i{display:inline-block;width:20px;height:20px}b{overflow:hidden}</style>"
        "<aside></aside><section id='row'><ruby><b id='base'>A</b><rt><i id='ink'></i></rt></ruby>"
        "<br id='end' clear='ALL'></section>");
    for (const char* height : {"height:50px", "height:100px", "height:150px", "height:50px"}) {
        ASSERT_TRUE(element("ink")->set_attribute("style", height));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        EXPECT_FLOAT_EQ(element("ink")->y, element("base")->y + element("base")->height);
        EXPECT_FLOAT_EQ(element("row")->height, max(150.0f, 20.0f + element("ink")->height));
    }
    ASSERT_TRUE(element("end")->set_attribute("style", "clear:none"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    EXPECT_LT(element("row")->height, 100.0f);
}

TEST_F(DynamicLayoutTest, RubyAlignmentSpaceBelongsToTheInlineAroundAnAtomicChild) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
        "body{margin:0;font:20px/3 Ahem}i{display:inline-block;width:20px;height:20px}"
        "main{writing-mode:vertical-rl}</style>"
        "<div><ruby id='row'><span style='margin:0 5px' id='outer'><i id='child'></i></span><rt>XXXXXXXX</rt></ruby></div>"
        "<div><ruby><span id='wrap'><b id='nested'><em style='display:contents'>"
        "<i id='emptyAtom' style='width:0;height:0'></i></em></b></span><rt>XXXX</rt></ruby></div>"
        "<div>X<span id='separator'><em style='display:contents'> </em></span>Y</div>"
        "<main><ruby><span id='column'><i id='vertical' style='writing-mode:horizontal-tb'>X</i></span>"
        "<rt>XXXXXXXX</rt></ruby></main>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("outer")->x, 5);
        EXPECT_FLOAT_EQ(element("outer")->width, 70);
        EXPECT_FLOAT_EQ(element("child")->x, 30);
        EXPECT_FLOAT_EQ(element("child")->width, 20);
        EXPECT_FLOAT_EQ(element("wrap")->width, 40);
        EXPECT_FLOAT_EQ(element("nested")->width, 40);
        EXPECT_FLOAT_EQ(element("emptyAtom")->width, 0);
        EXPECT_FLOAT_EQ(element("emptyAtom")->x, 20);
        EXPECT_FLOAT_EQ(element("separator")->width, 20);
        EXPECT_FLOAT_EQ(element("column")->height, 80);
        EXPECT_FLOAT_EQ(element("vertical")->y - element("column")->y, 30);
    }
    ASSERT_TRUE(element("row")->set_attribute("style", "display:inline"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    EXPECT_FLOAT_EQ(element("outer")->width, 20);
}

TEST_F(DynamicLayoutTest, RubyLookaheadKeepsClosingPunctuationOnTheBaseLine) {
    load("<!doctype html><meta charset='utf-8'><style>body{margin:0;font:16px/2 serif}"
        "div{width:2em}</style><div id='plain'>あい）か</div>"
        "<div id='closing'>あ<ruby>べ<rt>る</rt></ruby>）か</div>"
        "<div id='both' style='width:3em'>あ（<ruby>べ<rt>る</rt></ruby>）か</div>"
        "<div id='fits' style='width:3em'>あ<ruby>べ<rt>る</rt></ruby>）か</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("plain")->height, 96);
        EXPECT_FLOAT_EQ(element("closing")->height, 96);
        EXPECT_FLOAT_EQ(element("both")->height, 96);
        EXPECT_FLOAT_EQ(element("fits")->height, 64);
    }
}

TEST_F(DynamicLayoutTest, ShiftedRubyReservesSpaceOnTheReadingSide) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:16px/1 Ahem}div{border:1px solid}</style>"
         "<div id='raised'>before <span style='vertical-align:32px'><ruby>base<rt id='upper'>annotation</rt>"
         "</ruby></span> after</div><div id='lowered'>before <ruby style='ruby-position:under;vertical-align:-32px'>"
         "base<rt id='lower'>annotation</rt></ruby> after</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("raised")->height, 58);
        EXPECT_FLOAT_EQ(element("lowered")->height, 58);
        EXPECT_FLOAT_EQ(element("upper")->y, 1);
        EXPECT_FLOAT_EQ(element("lower")->y + element("lower")->height, 57);
    }
}

TEST_F(DynamicLayoutTest, RubyInlinifiedTableInputKeepsItsTextBaseline) {
    load("<!doctype html><style>body{margin:0;font:14px/3 monospace}"
         "input{width:20px;appearance:none;border:1px solid}"
         "ruby input{display:table}</style>"
         "<div>A<input id=plain style='display:inline-block'>"
         "<input id=table style='display:inline-table'>"
         "<ruby><rb><span>A<input id=base>B</span></rb></ruby>B</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        DomElement* plain = element("plain");
        ASSERT_NE(plain, nullptr);
        ASSERT_GT(plain->height, 0.0f);
        for (const char* id : {"table", "base"}) {
            DomElement* control = element(id);
            ASSERT_NE(control, nullptr);
            EXPECT_EQ(control->display.inner, CSS_VALUE_TABLE);
            EXPECT_FLOAT_EQ(control->height, plain->height);
            EXPECT_FLOAT_EQ(control->y, plain->y) << id;
        }
    }
}

TEST_F(DynamicLayoutTest, NestedTextResolvesWhitespaceForTheRequestedRange) {
    load("<!doctype html><div style='white-space:pre-line'><b><span id='line'>A \t\nB</span></b></div>"
         "<div><span id='normal'>A \t\nB</span></div>"
         "<pre><span id='preserve'>A \t\nB</span></pre><input id='button' type='button'>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        DomNode* line = element("line")->first_child;
        EXPECT_FALSE(layout_text_is_collapsible_whitespace(line));
        EXPECT_TRUE(layout_text_is_collapsible_whitespace(line, 1, 2));
        EXPECT_FALSE(layout_text_is_collapsible_whitespace(line, 1, 3));
        EXPECT_TRUE(layout_text_is_collapsible_whitespace(element("normal")->first_child, 1, 3));
        EXPECT_FALSE(layout_text_is_collapsible_whitespace(element("preserve")->first_child, 1, 2));
        EXPECT_EQ(layout_html_ua_white_space(element("button")), CSS_VALUE_PRE);
        EXPECT_EQ(layout_html_ua_white_space(element("normal")), CSS_VALUE__UNDEF);
    }
}

TEST_F(DynamicLayoutTest, RubyBaseSpaceCollapseCompetesWithTheShorthand) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:16px/2 Ahem} span{white-space-collapse:break-spaces}</style>"
         "<div><ruby><span id='keep'>A  B</span><rt>C</rt></ruby></div>"
         "<div><ruby><span id='reset' style='white-space:normal'>A  B</span><rt>C</rt></ruby></div>"
         "<div><ruby><span id='inherited' style='white-space:nowrap;white-space-collapse:preserve'>"
         "<b id='inner'>A  B</b></span><rt>C</rt></ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("keep")->width, 64);
        EXPECT_FLOAT_EQ(element("reset")->width, 48);
        EXPECT_FLOAT_EQ(element("inherited")->width, 64);
        EXPECT_EQ(get_white_space_value(element("inherited")->first_child), CSS_VALUE_PRE);
        EXPECT_EQ(get_white_space_value(element("inner")->first_child), CSS_VALUE_PRE);
        EXPECT_EQ(get_text_wrap_mode_value(element("inherited")), CSS_VALUE_NOWRAP);
        EXPECT_EQ(get_white_space_value(element("keep")->first_child), CSS_VALUE_BREAK_SPACES);
    }
}

TEST_F(DynamicLayoutTest, EmptyRubyReadingLeavesWrappedBaseFragmentsOnTheirOwnLines) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:16px/2 Ahem}div{width:0;direction:rtl}"
         "span{white-space-collapse:break-spaces}</style>"
         "<div><ruby><span id=plain>A  A  A</span></ruby></div>"
         "<div><ruby><span id=base>A  A  A</span><rt id=empty></rt></ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        DomElement* plain = element("plain");
        DomElement* base = element("base");
        ASSERT_NE(plain, nullptr);
        ASSERT_NE(base, nullptr);
        EXPECT_FLOAT_EQ(base->x, plain->x);
        EXPECT_FLOAT_EQ(base->width, plain->width);
        EXPECT_FLOAT_EQ(base->height, plain->height);
        EXPECT_FLOAT_EQ(element("empty")->height, 0.0f);
        TextRect* reference = lam::view_require_text(plain->first_child)->rect;
        TextRect* actual = lam::view_require_text(base->first_child)->rect;
        ASSERT_TRUE(reference && reference->next);
        for (; reference; reference = reference->next) {
            ASSERT_NE(actual, nullptr);
            EXPECT_FLOAT_EQ(actual->x, reference->x);
            EXPECT_FLOAT_EQ(actual->width, reference->width);
            EXPECT_EQ(actual->length, reference->length);
            actual = actual->next;
        }
        EXPECT_EQ(actual, nullptr);
    }
}

TEST_F(DynamicLayoutTest, ForcedBreakSplitsTheOuterBidiParagraphThroughIsolates) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/2 Ahem}div{direction:rtl;width:320px}"
         "span,b{unicode-bidi:isolate}b{padding:0 6px}i,b{font:inherit}"
         ".clone{box-decoration-break:clone;padding:0 10px}.left{padding-left:10px;direction:ltr}</style>"
         "<div><em id=a>A</em><span><i id=x>X</i><br id=br><i id=y>Y</i></span><em id=z>Z</em></div>"
         "<div>A<span><i class=clone>X<br id=cloned>Y</i></span><em id=tail>Z</em></div>"
         "<div><span><b><i class=clone>X<br id=nested>Y</i></b></span><em id=next>Z</em></div>"
         "<div>A<i class=left id=edge>X<br id=sliced>Y</i>Z</div>"
         "<div>A<span style='white-space:pre'>X\nY</span><em id=last>Z</em></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("a")->x, 300);
        EXPECT_FLOAT_EQ(element("x")->x, 280);
        EXPECT_FLOAT_EQ(element("br")->x, 280);
        EXPECT_FLOAT_EQ(element("y")->x, 300);
        EXPECT_FLOAT_EQ(element("z")->x, 280);
        EXPECT_FLOAT_EQ(element("cloned")->x, 270);
        EXPECT_FLOAT_EQ(element("tail")->x, 260);
        EXPECT_FLOAT_EQ(element("nested")->x, 284);
        EXPECT_FLOAT_EQ(element("next")->x, 254);
        EXPECT_FLOAT_EQ(element("sliced")->x, 280);
        EXPECT_FLOAT_EQ(element("edge")->x, 270);
        EXPECT_FLOAT_EQ(element("edge")->width, 50);
        EXPECT_FLOAT_EQ(element("last")->x, 280);
    }
}

TEST_F(DynamicLayoutTest, IsolatesKeepDecoratedBaseEdgesBetweenNeighbors) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/2 Ahem}b,i{font:inherit}i{padding:0 10px}b{margin:0 5px}"
         ".edge{border:3px solid}.isolate{unicode-bidi:isolate}</style>"
         "<div>A<ruby><i id='base'>X</i></ruby><span id='after'>Z</span></div>"
         "<div>A<span class='isolate'><b><i>X</i></b></span><span id='nested'>Z</span></div>"
         "<div>A<ruby><span class='edge'>X</span><b>Y</b></ruby><span id='second'>Z</span></div>"
         "<div>A<ruby><i>X</i><rt>R</rt></ruby><span id='reading'>Z</span></div>"
         "<div><span class='isolate' dir='rtl'><i id='start' style='padding-right:0'>X</i></span>"
         "<span id='right'>Z</span></div>"
         "<div><span class='isolate' dir='rtl'><i id='end' style='padding-left:0'>X</i></span>"
         "<span id='left'>Z</span></div>"
         "<div>A<span class='isolate'><i>X<br>Y</i></span><span id='slice'>Z</span></div>"
         "<div><span class='isolate'><i id='cloned' style='box-decoration-break:clone'>X<br id='cut'>Y</i></span>"
         "<span id='clone'>Z</span></div>"
         "<div style='width:100px;direction:rtl'><ruby style='direction:ltr'>"
         "<i id='opposite' style='padding-right:0'>X</i></ruby><span id='following'>Z</span></div>"
         "<div style='width:100px;direction:rtl'><span class='isolate'>"
         "<i id='reverse' style='box-decoration-break:clone'>X<br id='rtlcut'>Y</i></span>"
         "<span id='rtlafter'>Z</span></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        // the outer line consumes the nested margin box, including both inline edges.
        EXPECT_FLOAT_EQ(element("base")->x, 20);
        EXPECT_FLOAT_EQ(element("after")->x, 60);
        EXPECT_FLOAT_EQ(element("nested")->x, 70);
        EXPECT_FLOAT_EQ(element("second")->x, 76);
        EXPECT_FLOAT_EQ(element("reading")->x, 60);
        EXPECT_FLOAT_EQ(element("start")->x, 0);
        EXPECT_FLOAT_EQ(element("end")->x, 0);
        EXPECT_FLOAT_EQ(element("right")->x, 30);
        EXPECT_FLOAT_EQ(element("left")->x, 30);
        EXPECT_FLOAT_EQ(element("slice")->x, 30);
        EXPECT_FLOAT_EQ(element("clone")->x, 40);
        EXPECT_FLOAT_EQ(element("cut")->x, 30);
        EXPECT_FLOAT_EQ(element("cloned")->width, 40);
        EXPECT_FLOAT_EQ(element("opposite")->x, 70);
        EXPECT_FLOAT_EQ(element("following")->x, 50);
        EXPECT_FLOAT_EQ(element("reverse")->width, 40);
        EXPECT_FLOAT_EQ(element("rtlcut")->x, 70);
        EXPECT_FLOAT_EQ(element("rtlafter")->x, 40);
    }
}

TEST_F(DynamicLayoutTest, RubyInterSegmentSpacePreservesTheUnpairedReadingAdvance) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/3 Ahem}rb{margin:0 5px}</style><div id='line'>"
         "<ruby id='pair'><rb>base1</rb><rb>base2</rb><rt>text1</rt><rt>text2</rt> "
         "<rb>base1</rb><rb>base2</rb><rt>text1</rt><rt id='end'>text2</rt></ruby><i id='after'>X</i></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("end")->x + element("end")->width, 560);
        EXPECT_FLOAT_EQ(element("after")->x, 560);
        EXPECT_FLOAT_EQ(element("pair")->width, element("after")->x - element("pair")->x);
    }
}

TEST_F(DynamicLayoutTest, RubyBaseSeparatorsAlignWithTheirText) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
        "body{margin:0;font:20px/3 Ahem}</style>"
        "<ruby id='base'>A<span id='gap'> </span><span id='text'> B </span><span id='empty'> </span>C"
        "<rt id='reading'>abc</rt></ruby>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("gap")->width, 20);
        EXPECT_FLOAT_EQ(element("gap")->y, element("text")->y);
        EXPECT_FLOAT_EQ(element("empty")->width, 0);
        EXPECT_FLOAT_EQ(element("empty")->y, element("text")->y);
        EXPECT_FLOAT_EQ(element("reading")->y + element("reading")->height, element("base")->y);
    }
}

TEST_F(DynamicLayoutTest, RubyInterAnnotationSpaceBelongsToTheReadingLine) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/3 Ahem}</style>"
         "<div><ruby id='spaced'>AB<rt id='first'>x</rt>  <rt id='last'>y</rt></ruby></div>"
         "<div><ruby id='joined'>AB<rt>x</rt><rt>y</rt></ruby></div>"
         "<div style='line-height:1'><ruby id='tight'>AB<rt id='left'>x</rt> <rt>y</rt></ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        DomElement* first = element("first");
        DomElement* last = element("last");
        ASSERT_NE(first, nullptr);
        ASSERT_NE(last, nullptr);
        // the inter-annotation whitespace inherits the ruby font, and collapses once.
        EXPECT_FLOAT_EQ(last->x - (first->x + first->width), 20.0f);
        EXPECT_FLOAT_EQ(element("spaced")->width - element("joined")->width, 20.0f);
        EXPECT_FLOAT_EQ(last->y, first->y);
        // the 20px anonymous separator shares the 10px readings' baseline.
        for (DomElement* reading : {first, element("left")}) {
            ViewText* separator = lam::view_require_text(reading->next_sibling);
            ASSERT_NE(separator->rect, nullptr);
            EXPECT_FLOAT_EQ(separator->rect->y + 16, reading->y + 8);
            EXPECT_FLOAT_EQ(separator->rect->y + separator->rect->height, reading->parent->y);
        }
    }
}

TEST_F(DynamicLayoutTest, RubyAnnotationSeparatorCannotTrimTheFollowingBaseRun) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/3 Ahem}rt{font:10px/1 Ahem}</style>"
         "<div>A<ruby id='spaced'><rt></rt> <rt></rt></ruby>B</div>"
         "<div>A<ruby id='joined'><rt></rt><rt></rt></ruby>B</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        // the separator's advance cannot consume any of the following B.
        for (const char* id : {"spaced", "joined"}) {
            DomElement* ruby = element(id);
            ASSERT_NE(ruby, nullptr);
            TextRect* following = lam::view_require_text(ruby->next_sibling)->rect;
            ASSERT_NE(following, nullptr);
            EXPECT_FLOAT_EQ(following->width, 20.0f) << id;
        }
    }
}

TEST_F(DynamicLayoutTest, RubyEmptyReadingSeparatorSharesTheFollowingColumn) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/3 Ahem}rt{font:10px/1 Ahem}ruby{ruby-overhang:none}</style>"
         "<div>Q<ruby id=group><rt id=first></rt> <rt id=second></rt></ruby><span id=tail>Z</span></div>"
         "<div>Q<ruby id=many><rt></rt>  <rt></rt> <rt></rt></ruby>Z</div>"
         "<div>Q<ruby id=nested><rt><em></em></rt> <rt></rt></ruby>Z</div>"
         "<div><ruby id=alone><rt></rt> <rt></rt></ruby></div>"
         "<div id=one><ruby><rt></rt></ruby></div><div id=none><ruby> </ruby></div>"
         "<div>Q <ruby id=after><rt></rt> <rt></rt></ruby>Z</div>"
         "<div id=narrow style='width:40px'>Q<ruby id=wrap><rt></rt> <rt></rt></ruby>Z</div>"
         "<div id=minimum style='width:min-content'>Q<ruby><rt></rt> <rt></rt></ruby>Z</div>"
         "<div id=maximum style='width:max-content'>Q<ruby><rt></rt> <rt></rt></ruby>Z</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        DomElement* group = element("group");
        DomElement* first = element("first");
        DomElement* second = element("second");
        ASSERT_TRUE(group && first && second);
        EXPECT_FLOAT_EQ(group->width, 20.0f);
        EXPECT_FLOAT_EQ(first->width, 0.0f);
        EXPECT_FLOAT_EQ(first->height, 0.0f);
        EXPECT_FLOAT_EQ(second->width, 20.0f);
        EXPECT_FLOAT_EQ(second->height, 0.0f);
        EXPECT_FLOAT_EQ(second->x, group->x);
        EXPECT_FLOAT_EQ(element("tail")->x, 40.0f);
        EXPECT_FLOAT_EQ(element("many")->width, 20.0f);
        EXPECT_FLOAT_EQ(element("nested")->width, 20.0f);
        for (const char* id : {"alone", "after", "wrap"}) EXPECT_FLOAT_EQ(element(id)->width, 0.0f) << id;
        EXPECT_FLOAT_EQ(element("alone")->parent->height, 60.0f);
        EXPECT_FLOAT_EQ(element("one")->height, 60.0f);
        EXPECT_FLOAT_EQ(element("none")->height, 0.0f);
        EXPECT_FLOAT_EQ(element("narrow")->height, 120.0f);
        ViewText* prefix = lam::view_as<RDT_VIEW_TEXT>(element("narrow")->first_child);
        ASSERT_TRUE(prefix && prefix->rect);
        EXPECT_FLOAT_EQ(element("wrap")->y, prefix->rect->y);
        EXPECT_FLOAT_EQ(element("minimum")->width, 20.0f);
        EXPECT_FLOAT_EQ(element("maximum")->width, 60.0f);
        ViewText* source = lam::view_as<RDT_VIEW_TEXT>(first->next_sibling);
        ASSERT_NE(source, nullptr);
        TextRect* space = source->rect;
        ASSERT_NE(space, nullptr);
        EXPECT_FLOAT_EQ(space->x, second->x);
        EXPECT_FLOAT_EQ(space->y, group->y);
        EXPECT_FLOAT_EQ(space->width, 20.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyBidiPreservesColumnsWithAnonymousEmptyBases) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/3 Ahem}rt{font:10px/1 Ahem}ruby{ruby-overhang:none}"
         "rbc{display:ruby-base-container}rb{display:ruby-base}rb,rbc{unicode-bidi:isolate}</style>"
         "<div>A<ruby id='empty'><rt>x</rt> <rt>y</rt><rbc id='one'>Z</rbc></ruby>B</div>"
         "<div>A<ruby id='partial'>A<rt>x</rt> <rt>y</rt><rbc id='two'>Z</rbc></ruby>B</div>"
         "<div>A<ruby id='joined'>A<rt>x</rt><rt>y</rt><rbc id='three'>Z</rbc></ruby>B</div>"
         "<div>A<ruby id='middle'><rb>X</rb><rb id='four'>Z</rb><rt>x</rt> <rt>y</rt></ruby>B</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        // the isolated Z follows the preceding columns, including any anonymous gap.
        struct Row { const char* ruby; const char* last; float start; };
        const Row rows[] = {{"empty", "one", 60}, {"partial", "two", 70},
                            {"joined", "three", 50}, {"middle", "four", 60}};
        for (const Row& row : rows) {
            DomElement* ruby = element(row.ruby);
            ASSERT_NE(ruby, nullptr);
            EXPECT_FLOAT_EQ(ruby->x, 20.0f) << row.ruby;
            EXPECT_FLOAT_EQ(element(row.last)->x, row.start) << row.ruby;
            TextRect* following = lam::view_require_text(ruby->next_sibling)->rect;
            ASSERT_NE(following, nullptr);
            EXPECT_FLOAT_EQ(ruby->x + ruby->width, following->x) << row.ruby;
        }
    }
}

TEST_F(DynamicLayoutTest, BlockRubyWithoutBaseAlignsTheReadingAdvanceOnce) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/1 Ahem}div{width:150px}ruby{display:block ruby}"
         "i{font:10px/1 Ahem;display:ruby-text}.grid{display:grid}"
         ".grid ruby{display:ruby;border:3px solid;padding:0 5px}</style>"
         "<div><ruby><i id=start>YY</i></ruby></div>"
         "<div class=grid><ruby><i id=grid>YY</i></ruby></div>"
         "<div style='text-align:center'><ruby><i id=first>Y</i><i id=second>XX</i></ruby></div>"
         "<div style='text-align:right'><ruby><i id=end>YY</i></ruby></div>"
         "<div dir=rtl><ruby><i id=right>Y</i><i id=left>XX</i></ruby></div>"
         "<div><ruby>X<i id=paired>Y</i><i id=last>ZZ</i></ruby></div>");
    struct Placement { const char* id; float start; float width; };
    const Placement placements[] = {{"start", 0, 20}, {"grid", 8, 20},
        {"first", 60, 10}, {"second", 70, 20}, {"end", 130, 20},
        {"right", 140, 10}, {"left", 120, 20}, {"paired", 0, 20}, {"last", 20, 20}};
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        for (const Placement& placement : placements) {
            SCOPED_TRACE(placement.id);
            DomElement* reading = element(placement.id);
            ASSERT_NE(reading, nullptr);
            EXPECT_FLOAT_EQ(reading->x, placement.start);
            EXPECT_FLOAT_EQ(reading->width, placement.width);
        }
    }
}

TEST_F(DynamicLayoutTest, RubyEmptyBaseKeepsItsOriginInsideDecorations) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/1 Ahem}ruby{margin:0 3px 0 7px;padding:7px 3px 3px 5px;"
         "border:3px solid;ruby-overhang:none}rt{font:10px/1 Ahem}.below{ruby-position:under}</style>"
         "<div>Q<ruby id=over><rt id=top>YY</rt></ruby><span id=tail>Z</span></div>"
         "<div>Q<ruby id=under class=below><rt id=bottom>YY</rt></ruby><span id=end>Z</span></div>"
         "<div id=line><ruby id=mixed><rt id=first>YY</rt>A<rt id=second>ZZ</rt></ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        for (const char* name : {"over", "under", "mixed"}) {
            SCOPED_TRACE(name);
            ViewSpan* ruby = lam::view_require<RDT_VIEW_INLINE>(element(name));
            bool mixed = ruby == element("mixed");
            // repeated geometry queries must not add the inline margin again.
            for (int pass = 0; pass < 3; pass++) {
                EXPECT_FLOAT_EQ(ruby->x, mixed ? 7.0f : 27.0f);
                EXPECT_FLOAT_EQ(ruby->width, mixed ? 54.0f : 34.0f);
                if (pass < 2) recompute_span_bounding_box_after_line_layout(ruby, false);
            }
        }
        EXPECT_FLOAT_EQ(element("top")->x, 35.0f);
        EXPECT_FLOAT_EQ(element("bottom")->x, 35.0f);
        EXPECT_FLOAT_EQ(element("tail")->x, 64.0f);
        EXPECT_FLOAT_EQ(element("end")->x, 64.0f);
        EXPECT_FLOAT_EQ(element("top")->y + element("top")->height, element("tail")->y);
        EXPECT_FLOAT_EQ(element("bottom")->y, element("end")->y + element("end")->height);
        EXPECT_FLOAT_EQ(element("line")->height, 30.0f);
        EXPECT_FLOAT_EQ(element("first")->y, element("second")->y);
    }
}

TEST_F(DynamicLayoutTest, RubyCenteredEmptyInlineRetainsItsColumnWhenTheStrutAppears) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/1 Ahem}rt{font:10px/1 Ahem}ruby{ruby-overhang:none}</style>"
         "<div><ruby id=a><span id=b></span><rt id=c>YY</rt></ruby></div>"
         "<div>Q<ruby id=d><span id=e></span><rt id=f>YY</rt></ruby>Z</div>");
    struct Row { const char* ruby; const char* empty; const char* reading; float start; };
    const Row rows[] = {{"a", "b", "c", 0}, {"d", "e", "f", 20}};
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        for (const Row& row : rows) {
            SCOPED_TRACE(row.ruby);
            EXPECT_FLOAT_EQ(element(row.ruby)->x, row.start);
            EXPECT_FLOAT_EQ(element(row.ruby)->width, 20.0f);
            EXPECT_FLOAT_EQ(element(row.empty)->x, row.start + 10.0f);
            EXPECT_FLOAT_EQ(element(row.empty)->width, 0.0f);
            EXPECT_FLOAT_EQ(element(row.reading)->x, row.start);
        }
    }
}

TEST_F(DynamicLayoutTest, ZeroSizeInlinesStayOnTheBaselineInsideAndOutsideRuby) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/3 Ahem}rb{font-size:0}rt{font:10px/1 Ahem}"
         "i{display:inline-block}.base{display:ruby-base}ruby{ruby-overhang:none}.short{line-height:1}</style>"
         "<div><span><rb id=plain></rb></span><span id=a>Z</span></div>"
         "<div><ruby><rb id=empty></rb><rt>TT</rt></ruby><span id=b>Z</span></div>"
         "<div><ruby><rb id=nested><span></span></rb><rt>TT</rt></ruby><span id=c>Z</span></div>"
         "<div><ruby><rb id=unit class=base><i></i></rb><rt>TT</rt></ruby><span id=d>Z</span></div>"
         "<div class=short><span><rb id=point></rb></span>Z</div>"
         "<div class=short>Z<span><rb id=letter>A</rb></span></div>"
         "<div class=short><span style='font-size:10px' id=small></span>Z</div>");
    struct Row { const char* box; const char* neighbor; };
    const Row rows[] = {{"plain", "a"}, {"empty", "b"}, {"nested", "c"}, {"unit", "d"}};
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        for (const Row& row : rows) {
            SCOPED_TRACE(row.box);
            EXPECT_FLOAT_EQ(element(row.box)->height, 0.0f);
            EXPECT_FLOAT_EQ(element(row.box)->y, element(row.neighbor)->y + 16.0f);
        }
        EXPECT_FLOAT_EQ(element("point")->y, 16.0f);
        EXPECT_FLOAT_EQ(element("letter")->y, 16.0f);
        EXPECT_FLOAT_EQ(element("small")->y, 8.0f);
    }
}

TEST_F(DynamicLayoutTest, InlineWrapIncludesClosingEdgesBeyondCollapsedSpaces) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/2 Ahem}div{width:125px}b,i{font:inherit}i{padding:0 20px}"
         "#wide,.exact{width:140px}.exact i:last-child{white-space:nowrap}</style>"
         "<div id=plain><span><i>X </i><i id=end>Y </i></span></div>"
         "<div id=row><ruby><i> <b>X</b> </i> <i id=next> <b>Y</b> </i></ruby></div>"
         "<div id=wide><ruby><i>X </i> <i id=fits> Y </i></ruby></div>"
         "<div id=joined><ruby><i>XX</i><i id=same>YY</i></ruby></div>"
         "<div id=comment><ruby><i>X </i> <i><b>Y </b><!-- --></i></ruby></div>"
         "<div class=exact id=leading><ruby><i>X </i> <i> Y</i></ruby></div>"
         "<div class=exact id=both><span><i>X </i> <i> Y </i></span></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        for (const char* id : {"plain", "row", "comment"}) EXPECT_FLOAT_EQ(element(id)->height, 80.0f);
        for (const char* id : {"end", "next"}) {
            EXPECT_FLOAT_EQ(element(id)->x, 0.0f);
            EXPECT_FLOAT_EQ(element(id)->y, 50.0f);
        }
        for (const char* id : {"wide", "joined", "leading", "both"}) EXPECT_FLOAT_EQ(element(id)->height, 40.0f);
        EXPECT_FLOAT_EQ(element("fits")->x, 80.0f);
        EXPECT_FLOAT_EQ(element("same")->x, 80.0f);
    }
}

TEST_F(DynamicLayoutTest, InlineWrapRespectsFloatPlacementAndTheFirstPositionedFragment) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/1 Ahem}div{display:flow-root;width:40px}span{position:relative}"
         "i{font:inherit;float:left}i+i{float:right}b{position:absolute;left:0;top:0;width:20px;height:20px}</style>"
         "<div>A <i id=first>X</i> <i id=next>X</i> B</div>"
         "<div>A <span> <b id=anchored></b> B</span></div>"
         "<div>A <span><b id=wrapped></b> B</span></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("first")->y, 0.0f);
        EXPECT_FLOAT_EQ(element("next")->y, 20.0f);
        for (bool space_inside : {false, true}) {
            DomElement* child = element(space_inside ? "anchored" : "wrapped");
            ASSERT_TRUE(child && child->parent && child->parent->parent);
            float x = 0.0f, y = 0.0f;
            view_get_layout_position(child, nullptr, &x, &y);
            EXPECT_FLOAT_EQ(x, space_inside ? 20.0f : 0.0f);
            EXPECT_FLOAT_EQ(y - child->parent->parent->y, space_inside ? 0.0f : 20.0f);
        }
    }
}

TEST_F(DynamicLayoutTest, EmptyInlineBidiScopeWrapsBeforeAnOverflowingAtomicSibling) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:10px/1 Ahem}div{width:30px}span{font-size:20px;unicode-bidi:isolate}"
         "i{display:inline-block;font:10px/1 Ahem}ruby{display:block ruby}"
         "ruby span{display:ruby-base-container}</style>"
         "<div id=fit><span></span><i>ABC</i></div>"
         "<div id=normal><span style='unicode-bidi:normal'></span><i>ABCD</i></div>"
         "<div id=nowrap style='white-space:nowrap'><span></span><i>ABCD</i></div>"
         "<div id=plain><span></span><i>ABCD</i></div>"
         "<div><ruby id=row><span></span><i>ABCD</i></ruby></div>"
         "<div id=center style='text-align:center'><span style='unicode-bidi:embed'></span><i>ABCD</i></div>"
         "<div id=rtl style='direction:rtl'><span style='unicode-bidi:bidi-override'></span><i>ABCD</i></div>"
         "<div id=short style='direction:rtl'><span></span><i>A</i></div>"
         "<div id=explicit style='white-space:nowrap'><span></span><wbr><i>ABCD</i></div>"
         "<div id=opportunity><wbr></div>"
         "<div id=right style='direction:rtl'><span style='border-right:2px solid'></span><i>ABCD</i></div>"
         "<div id=border><span style='border-right:2px solid'></span><i>ABCD</i></div>");
    struct Row { const char* owner; float height, x, width, empty_height, atomic_y; };
    const Row rows[] = {
        {"fit", 20, 0, 0, 20, 8}, {"normal", 20, 0, 0, 20, 8}, {"nowrap", 20, 0, 0, 20, 8},
        {"plain", 10, 0, 0, 0, 0}, {"row", 10, 0, 0, 0, 0}, {"center", 10, 15, 0, 0, 0},
        {"rtl", 10, 30, 0, 0, 0}, {"short", 20, 30, 0, 20, 8},
        {"explicit", 30, 0, 0, 20, 20}, {"border", 30, 0, 2, 20, 20}, {"right", 30, 28, 2, 20, 20}
    };
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("opportunity")->height, 10.0f);
        for (const Row& row : rows) {
            SCOPED_TRACE(row.owner);
            DomElement* owner = element(row.owner);
            ASSERT_TRUE(owner && owner->first_child);
            View* empty = owner->first_child;
            View* atomic = owner->last_child;
            ASSERT_TRUE(atomic);
            EXPECT_FLOAT_EQ(owner->height, row.height);
            EXPECT_FLOAT_EQ(empty->x, row.x);
            EXPECT_FLOAT_EQ(empty->width, row.width);
            EXPECT_FLOAT_EQ(empty->height, row.empty_height);
            EXPECT_FLOAT_EQ(empty->y, 0.0f);
            EXPECT_FLOAT_EQ(atomic->y, row.atomic_y);
        }
    }
}

TEST_F(DynamicLayoutTest, RubyTrailingWbrEndsLookaheadAtTheOccupiedLine) {
    load("<!doctype html><html lang=ja><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/1 Ahem}div{width:20px}ruby{ruby-overhang:none}"
         "i{display:inline-block}</style>"
         "<div id=end>前（<ruby>一<wbr></ruby></div>"
         "<div id=group style='width:60px;white-space:nowrap'>X<wbr> X<i id=box>ABCD</i></div>"
         "<div style='width:60px;direction:rtl;white-space:nowrap'>"
         "X<wbr>X<i style='margin-left:20px'>A</i><br id=stop>X</div>"
         "<div style='width:60px;direction:rtl'>"
         "<ruby id=level><i id=inner style='margin-left:20px'>A</i></ruby><br id=tail>X</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("end")->height, 40.0f);
        EXPECT_FLOAT_EQ(element("group")->height, 40.0f);
        EXPECT_FLOAT_EQ(element("box")->x, 20.0f);
        EXPECT_FLOAT_EQ(element("box")->y, 20.0f);
        EXPECT_FLOAT_EQ(element("stop")->x, 0.0f);
        EXPECT_FLOAT_EQ(element("level")->x, 20.0f);
        EXPECT_FLOAT_EQ(element("inner")->x, 40.0f);
        EXPECT_FLOAT_EQ(element("tail")->x, 20.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyAndInlineWrappersKeepTheAlignedEmptyBidiFragment) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:10px/1 Ahem}div{width:30px;text-align:center}"
         "b{font:20px/1 Ahem;unicode-bidi:embed}i{display:inline-block;font:10px/1 Ahem}</style>"
         "<div><span id=plain><b></b><i>ABCD</i></span></div>"
         "<div style='direction:rtl;text-align:start'><ruby id=row><b></b><i>ABCD</i></ruby></div>"
         "<div style='text-align:start'><ruby id=fit>"
         "<b style='border-right:2px solid;unicode-bidi:isolate'></b><i>A</i></ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("fit")->x, 0.0f);
        EXPECT_FLOAT_EQ(element("fit")->last_child->x, 2.0f);
        for (const char* id : {"plain", "row"}) {
            SCOPED_TRACE(id);
            DomElement* wrapper = element(id);
            ASSERT_TRUE(wrapper && wrapper->first_child);
            View* empty = wrapper->first_child;
            View* atomic = empty->next();
            ASSERT_TRUE(atomic);
            bool rtl = wrapper == element("row");
            EXPECT_FLOAT_EQ(empty->height, 0.0f);
            EXPECT_FLOAT_EQ(empty->x, rtl ? 30.0f : 15.0f);
            EXPECT_FLOAT_EQ(atomic->x, rtl ? -10.0f : 0.0f);
            EXPECT_FLOAT_EQ(wrapper->x, atomic->x);
            EXPECT_FLOAT_EQ(wrapper->width, atomic->width);
        }
    }
}

TEST_F(DynamicLayoutTest, RubyReplacedChildrenUseInlineBoxesForInternalDisplay) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/2 Ahem}input{appearance:none;padding:0;margin:0;border:0;"
         "width:30px;height:20px;vertical-align:top}</style>"
         "<div><ruby><span>X<input id='row' style='display:table-header-group'>Y</span></ruby></div>"
         "<div><ruby>X<input id='reading' style='display:ruby-text'>Y</ruby></div>"
         "<div><span>X<input id='cell' style='display:table-cell'>Y</span></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        struct Case { const char* id; CssEnum role; };
        const Case cases[] = {{"row", CSS_VALUE_TABLE_HEADER_GROUP}, {"reading", CSS_VALUE_RUBY_TEXT},
                              {"cell", CSS_VALUE_TABLE_CELL}};
        for (const Case& entry : cases) {
            DomElement* input = element(entry.id);
            ASSERT_NE(input, nullptr);
            // used inline layout must preserve the computed internal display for CSSOM.
            EXPECT_EQ(resolve_display_value(input).inner.mode(), entry.role) << entry.id;
            StrBuf* snapshot = strbuf_new();
            print_block_json(lam::view_require_block(input), snapshot, 0);
            strbuf_append_char(snapshot, '\0');
            EXPECT_NE(strstr(snapshot->str, css_enum_info(entry.role)->name), nullptr) << entry.id;
            strbuf_free(snapshot);
            EXPECT_FLOAT_EQ(input->x, 20.0f) << entry.id;
            EXPECT_FLOAT_EQ(input->width, 30.0f) << entry.id;
            ASSERT_NE(input->next_sibling, nullptr);
            ViewText* following = lam::view_as<RDT_VIEW_TEXT>(input->next_sibling.get());
            ASSERT_NE(following, nullptr);
            ASSERT_NE(following->rect, nullptr);
            EXPECT_FLOAT_EQ(following->rect->x, 50.0f) << entry.id;
        }
    }
}

TEST_F(DynamicLayoutTest, RubyLevelContainersIgnoreEdgesWithoutChangingUnitStyles) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/8 Ahem;background:white}#base{display:ruby-base-container}"
         "#reading{display:ruby-text-container}ruby>span{padding:7px;margin:5px;border:3px solid red}"
         ".units #base{display:ruby-base}.units #reading{display:ruby-text}</style>"
         "<ruby id='pair'><span id='base'>XX</span><span id='reading'>YY</span></ruby><span id='tail'>Z</span>");
    DomElement* pair = element("pair");
    ASSERT_NE(pair, nullptr);
    for (bool units : {false, true, false}) {
        ASSERT_TRUE(pair->set_attribute("class", units ? "units" : "levels"));
        radiant_recascade_document(document);
        for (bool retained : {false, true}) {
            layout_html_doc(&ui, document, retained);
            EXPECT_FLOAT_EQ(element("tail")->x, units ? 70.0f : 40.0f);
            RenderOutputTarget target = {};
            render_output_target_init(&target, RENDER_OUTPUT_SCREEN, nullptr);
            ASSERT_EQ(render_output_render_view_tree_to_target(&ui, document->view_tree, &target), 0);
            for (const char* id : {"base", "reading"}) {
                SCOPED_TRACE(id);
                DomElement* child = element(id);
                ASSERT_NE(child, nullptr);
                EXPECT_FLOAT_EQ(child->width, units ? 60.0f : 40.0f);
                EXPECT_FLOAT_EQ(child->height, units ? 40.0f : 20.0f);
                // the upper-left pixel is either the red unit border or the black Ahem glyph.
                ASSERT_GE(child->y, 0.0f);
                test_radiant_expect_surface_pixel(ui.surface, static_cast<unsigned>(child->x + 1.0f),
                    static_cast<unsigned>(child->y + 1.0f), units ? 255 : 0, 0, 0);
                // these properties retain their computed values even on a level container.
                char value[32];
                ASSERT_TRUE(css_prop_serialize_computed(child, CSS_PROPERTY_PADDING_TOP, 0,
                    value, sizeof(value)));
                EXPECT_STREQ(value, "7px");
            }
        }
    }
}

TEST_F(DynamicLayoutTest, RubyTrimmedReadingDoesNotAcquireTheBaseLineStrut) {
    load("<!doctype html><style>body{margin:0;font:24px/3 sans-serif}</style>"
         "<div><ruby><span id='base'>AB</span><rt id='blank'></rt></ruby></div>"
         "<div><ruby>AB<rt id='first'>x</rt><rt id='middle'><span id='space'> </span></rt>"
         "<rt id='last'>y</rt></ruby></div>"
         "<div><ruby>AB<rt id='decorated' style='padding:0 2px'></rt></ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        DomElement* blank = element("blank");
        ASSERT_NE(blank, nullptr);
        EXPECT_FLOAT_EQ(blank->width, element("base")->width);
        EXPECT_FLOAT_EQ(blank->height, 0.0f);
        EXPECT_GT(element("decorated")->height, 0.0f);
        DomElement* middle = element("middle");
        ASSERT_NE(middle, nullptr);
        EXPECT_FALSE(middle->ruby_annotation_hidden);
        EXPECT_FLOAT_EQ(middle->height, 0.0f);
        EXPECT_FLOAT_EQ(element("space")->height, 0.0f);
        EXPECT_FLOAT_EQ(middle->y, element("space")->y);
        EXPECT_GT(middle->y, element("first")->y);
        EXPECT_FLOAT_EQ(element("first")->y, element("last")->y);
    }
}

TEST_F(DynamicLayoutTest, RubyInlineLeadingAndBlockEnvelopesUseTheSameSourceFontBoxes) {
    load("<!doctype html><style>body{margin:0;font:64px/3 'Times New Roman'}</style>"
         "<div><ruby><span id='base'>XX</span><rt id='reading'>abc</rt></ruby></div>"
         "<div><ruby style='display:block ruby'><span id='block-base'>XX</span>"
         "<rt id='block-reading'>abc</rt></ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        DomElement* base = element("base");
        DomElement* reading = element("reading");
        DomElement* block_base = element("block-base");
        DomElement* block_reading = element("block-reading");
        ASSERT_NE(base, nullptr);
        ASSERT_NE(reading, nullptr);
        ASSERT_NE(block_base, nullptr);
        ASSERT_NE(block_reading, nullptr);
        EXPECT_FLOAT_EQ(base->height, block_base->height);
        EXPECT_FLOAT_EQ(reading->height, block_reading->height);
        EXPECT_FLOAT_EQ(block_reading->y + block_reading->height, block_base->y);
        float overlap = reading->y + reading->height - base->y;
        float leading = max(0.0f, base->height - 64.0f) + max(0.0f, reading->height - 32.0f);
        EXPECT_GE(overlap, 0.0f);
        EXPECT_LE(overlap, leading);
        if (leading > 0.0f && get_os2_typo_metrics(base->fontp()->font_handle).valid)
            EXPECT_GT(overlap, 0.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyDocumentRootUsesTheSameColumnLayoutAsABlockRuby) {
    load("<!doctype html><style>"
         "@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "html{display:ruby;font:20px/1 Ahem}body{display:contents}"
         "rbc{display:ruby-base-container}rtc{display:ruby-text-container}"
         "rb{display:ruby-base}rt{display:ruby-text;font-size:10px}</style>"
         "<body><rbc><rb id=base>A</rb></rbc><rtc><rt id=text>1234</rt></rtc></body>");
    for (const char* style : {"display:ruby", "display:block ruby", "display:ruby"}) {
        ASSERT_TRUE(document->root->set_attribute("style", style));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        DomElement* base = element("base");
        DomElement* reading = element("text");
        ASSERT_NE(base, nullptr);
        ASSERT_NE(reading, nullptr);
        EXPECT_EQ(document->root->display.inner, CSS_VALUE_RUBY);
        char computed[32];
        ASSERT_TRUE(css_prop_serialize_computed(document->root, CSS_PROPERTY_DISPLAY, 0,
            computed, sizeof(computed)));
        EXPECT_STREQ(computed, "block ruby");
        EXPECT_FLOAT_EQ(base->width, 40.0f);
        EXPECT_FLOAT_EQ(base->width, reading->width);
        EXPECT_FLOAT_EQ(base->x, reading->x);
        EXPECT_FLOAT_EQ(reading->y + reading->height, base->y);
        EXPECT_GE(document->root->height, base->height + reading->height);
    }
}

TEST_F(DynamicLayoutTest, RubyLevelUnderAnOrdinaryRootRetainsItsText) {
    load("<!doctype html><style>"
         "@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/1 Ahem;display:ruby-text-container}"
         "span{display:ruby-text}</style><body id=level><span id=value>ABC</span></body>");
    for (const char* style : {"display:ruby-text-container", "display:block",
            "display:ruby-text-container"}) {
        ASSERT_TRUE(element("level")->set_attribute("style", style));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        DomElement* value = element("value");
        ASSERT_NE(value, nullptr);
        EXPECT_FLOAT_EQ(value->width, 60.0f);
        EXPECT_GT(value->height, 0.0f);
        EXPECT_GT(document->root->height, 0.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyAnonymousLevelAtDocumentRootUsesTheBaseStrut) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "html,body{margin:0;font:20px/2 Ahem}body{display:ruby}"
         "span{display:ruby-text;font:20px/2 Ahem}</style><body id=body><span id=value>ABC</span></body>");
    DomElement* value = element("value");
    ASSERT_NE(value, nullptr);
    float reading_y = value->y;
    float line_height = document->root->height;
    for (const char* style : {"display:ruby-text-container", "display:block", "display:ruby"}) {
        SCOPED_TRACE(style);
        ASSERT_TRUE(element("body")->set_attribute("style", style));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        EXPECT_FLOAT_EQ(document->root->height, line_height);
        EXPECT_FLOAT_EQ(value->y, reading_y);
        EXPECT_FLOAT_EQ(value->width, 60.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyInternalRunsUseAnonymousContainersWithoutReparenting) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/2 Ahem}b{display:ruby-base;font-weight:normal}"
         "i{display:ruby-text;font:20px/2 Ahem}.under{ruby-position:under}"
         ".contents{display:contents}</style>"
         "<div id=loose><i id=read>XX</i><span id=tail>Z</span></div>"
         "<div id=control><ruby><i id=readRef>XX</i></ruby><span id=tailRef>Z</span></div>"
         "<div id=mixed class=under>Q<b id=base>X</b> <i id=under>YY</i><span id=end>Z</span></div>"
         "<div id=explicit class=under>Q<ruby><b id=baseRef>X</b> <i id=underRef>YY</i></ruby>"
         "<span id=endRef>Z</span></div>"
         "<div id=flat><span class=contents><i id=inside>XX</i></span><span id=after>Z</span></div>"
         "<div id=narrow style='width:35px'><b id=split>A B</b><i id=above>Y Z</i></div>"
         "<div id=wrapped style='width:35px'><ruby><b id=splitRef>A B</b><i id=aboveRef>Y Z</i></ruby></div>");
    DomElement* reading = element("under");
    ASSERT_NE(reading, nullptr);
    DomNode* parent = reading->parent;
    DomNode* source = reading->first_child;
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("loose")->height, element("control")->height);
        EXPECT_FLOAT_EQ(element("mixed")->height, element("explicit")->height);
        EXPECT_FLOAT_EQ(element("flat")->height, element("control")->height);
        EXPECT_FLOAT_EQ(element("narrow")->height, element("wrapped")->height);
        struct Pair { const char* actual; const char* wrapped; };
        const Pair pairs[] = {{"read", "readRef"}, {"tail", "tailRef"}, {"base", "baseRef"},
            {"under", "underRef"}, {"end", "endRef"}, {"inside", "readRef"}, {"after", "tailRef"},
            {"split", "splitRef"}, {"above", "aboveRef"}};
        for (const Pair& pair : pairs) {
            SCOPED_TRACE(pair.actual);
            DomElement* item = element(pair.actual);
            DomElement* control = element(pair.wrapped);
            ASSERT_NE(item, nullptr);
            ASSERT_NE(control, nullptr);
            EXPECT_FLOAT_EQ(item->x, control->x);
            EXPECT_FLOAT_EQ(item->y, control->y);
            EXPECT_FLOAT_EQ(item->width, control->width);
            EXPECT_FLOAT_EQ(item->height, control->height);
            TextRect* actual = lam::view_require_text(item->first_child)->rect;
            TextRect* expected = lam::view_require_text(control->first_child)->rect;
            for (; expected; expected = expected->next) {
                ASSERT_NE(actual, nullptr);
                EXPECT_EQ(actual->start_index, expected->start_index);
                EXPECT_EQ(actual->length, expected->length);
                EXPECT_FLOAT_EQ(actual->x, expected->x);
                EXPECT_FLOAT_EQ(actual->y, expected->y);
                actual = actual->next;
            }
            EXPECT_EQ(actual, nullptr);
        }
        EXPECT_EQ(reading->parent.get(), parent);
        EXPECT_EQ(reading->first_child.get(), source);
    }
}

TEST_F(DynamicLayoutTest, RubyMinContentJoinsTouchingEdgesWithoutChangingUsedBreaks) {
    load("<!doctype html><html lang=ja><meta charset=utf-8><style>"
         "@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/1 Ahem}div{width:min-content}ruby{ruby-overhang:none}rt{font:10px/1 Ahem}"
         "#pad ruby{margin:0 10px 0 20px;padding:0 20px 0 10px;border-left:5px solid;border-right:10px solid}"
         "#fixed{width:20px}#max{width:max-content}#any{overflow-wrap:anywhere}#lb{line-break:anywhere}"
         "#break{word-break:break-all}.inner ruby{overflow-wrap:anywhere}.local ruby{white-space:nowrap}</style>"
         "<div id=plain>前<span>一二三四</span>後</div>"
         "<div id=bare><ruby>一二三四</ruby></div>"
         "<div id=both>前<ruby><rb>一二</rb><rb>三四</rb></ruby>後</div>"
         "<div id=one>Q<ruby>一</ruby>Z</div>"
         "<div id=latin>前<ruby>AB</ruby>後</div>"
         "<div id=break>Q<ruby>A</ruby>Z</div>"
         "<div id=wrapped>前<span><ruby>一二</ruby></span>後</div>"
         "<div id=pair><ruby>一二</ruby><ruby>三四</ruby></div>"
         "<div id=pad>前<ruby>一二三四</ruby>後</div>"
         "<div id=annotated>前<ruby>一<rt>Y</rt></ruby>後</div>"
         "<div id=exit><ruby>一<rt>Y</rt></ruby>後</div>"
         "<div id=space>前 <ruby>一二三四</ruby> 後</div>"
         "<div id=wbr>前<wbr><ruby>一二</ruby><wbr>後</div>"
         "<div id=before>前<ruby><wbr>一</ruby>後</div>"
         "<div id=after>前<ruby>一<wbr></ruby>後</div>"
         "<div id=inner class=inner>Q<ruby>A</ruby>Z</div>"
         "<div id=empty class=inner>Q<ruby></ruby>Z</div>"
         "<div id=local class=local>前<ruby>一二</ruby>後</div>"
         "<div id=keep class=local>前<ruby>&#x200b;一</ruby></div>"
         "<div id=zero>前&#x200b;<ruby>一二</ruby>&#x200b;後</div>"
         "<div id=any>前<ruby>一二</ruby>後</div>"
         "<div id=lb>前<ruby>一二</ruby>後</div>"
         "<div id=max>前<ruby>一二三四</ruby>後</div>"
         "<div id=fixed>前<ruby>一二三四</ruby>後</div>");
    struct Row { const char* id; float width; };
    const Row rows[] = {{"plain", 20}, {"bare", 20}, {"both", 40}, {"one", 60}, {"latin", 80},
        {"break", 60}, {"wrapped", 40}, {"pair", 40}, {"pad", 80}, {"annotated", 40},
        {"exit", 20}, {"space", 20}, {"wbr", 20}, {"before", 40}, {"after", 40}, {"inner", 40},
        {"empty", 40}, {"local", 60}, {"keep", 40}, {"zero", 20}, {"any", 20}, {"lb", 20}, {"max", 120}};
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        for (const Row& row : rows) {
            SCOPED_TRACE(row.id);
            ASSERT_NE(element(row.id), nullptr);
            EXPECT_FLOAT_EQ(element(row.id)->width, row.width);
        }
        EXPECT_FLOAT_EQ(element("fixed")->height, element("plain")->height);
        EXPECT_FLOAT_EQ(element("fixed")->height, 120.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyAndInlineBidiScopesPreserveLogicalBreaks) {
    load("<!doctype html><html lang=ja><meta charset=utf-8><style>"
         "@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/1 Ahem}div{width:50px}span,rbc{unicode-bidi:isolate}"
         "rbc{display:ruby-base-container}#min{width:min-content}#keep{word-break:keep-all}</style>"
         "<div id=plain><span>一</span><span>二</span><span>三</span><span>四</span></div>"
         "<div id=levels><ruby><rbc>一</rbc><rbc>二</rbc><rbc>三</rbc><rbc>四</rbc></ruby></div>"
         "<div id=min><span>一</span><span>二</span></div>"
         "<div id=keep><span>一</span><span>二</span><span>三</span><span>四</span></div>");
    // CSS Text §1.5 keeps the characters adjacent before bidi reordering.
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("plain")->height, 40.0f);
        EXPECT_FLOAT_EQ(element("levels")->height, 40.0f);
        EXPECT_FLOAT_EQ(element("min")->width, 20.0f);
        EXPECT_FLOAT_EQ(element("min")->height, 40.0f);
        EXPECT_FLOAT_EQ(element("keep")->height, 20.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyAndInlineIsolatesUseEmergencyBreaksOnlyOnOverflow) {
    load("<!doctype html><style>"
         "@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/1 Ahem}div{width:65px;overflow-wrap:anywhere}"
         "b{font-weight:normal;unicode-bidi:isolate}rb{display:ruby-base}"
         "#levels{overflow-wrap:break-word}rbc{display:ruby-base-container}</style>"
         "<div id=word>ABCDEFGH</div>"
         "<div id=inline><b>A</b><b>B</b><b>C</b><b>D</b><b>E</b><b>F</b><b>G</b><b>H</b></div>"
         "<div id=bases><ruby><rb>A</rb><rb>B</rb><rb>C</rb><rb>D</rb><rb>E</rb><rb>F</rb><rb>G</rb><rb>H</rb></ruby></div>"
         "<div id=levels><ruby><rbc>AB</rbc><rbc>CD</rbc><rbc>EF</rbc><rbc>GH</rbc></ruby></div>"
         "<div id=normal>X <b>A</b><b>B</b><b>C</b></div>"
         "<div id=before>X <b>ABC</b></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        // three glyphs fit per line. The last line contains the two remaining glyphs.
        for (const char* id : {"word", "inline", "bases", "levels"}) {
            SCOPED_TRACE(id);
            EXPECT_FLOAT_EQ(element(id)->height, 60.0f);
        }
        EXPECT_FLOAT_EQ(element("normal")->height, 40.0f);
        EXPECT_FLOAT_EQ(element("before")->height, 40.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyAndInlineAnywhereWrapPunctuationAsCharacterUnits) {
    load("<!doctype html><style>"
         "@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/1 Ahem}div{width:50px;line-break:anywhere}"
         "rb{display:ruby-base}rbc{display:ruby-base-container}</style>"
         "<div id=plain>A(BC)D/E</div>"
         "<div id=inline>A<span>(</span>BC<span>)</span>D/E</div>"
         "<div id=base><ruby><rb>A</rb><rb id=open>(</rb><rb id=next>BC</rb><rb>)D/E</rb></ruby></div>"
         "<div id=levels><ruby><rbc>?!</rbc><rbc>?!</rbc><rbc>?!</rbc></ruby></div>"
         "<div id=multiple><ruby>[[[[[[</ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        for (const char* id : {"plain", "inline", "base"}) {
            SCOPED_TRACE(id);
            EXPECT_FLOAT_EQ(element(id)->height, 80.0f);
        }
        EXPECT_FLOAT_EQ(element("open")->x, 20.0f);
        EXPECT_FLOAT_EQ(element("next")->x, 0.0f);
        EXPECT_FLOAT_EQ(element("levels")->height, 60.0f);
        EXPECT_FLOAT_EQ(element("multiple")->height, 60.0f);
    }
}

TEST_F(DynamicLayoutTest, InlineFloatMovesOnlyItsLineDespiteNegativeLeading) {
    load("<!doctype html><style>"
         "@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/8px Ahem}div{display:flow-root;width:320px}"
         "ruby{ruby-overhang:none}rt{font:10px/1 Ahem}b,.float{float:left;width:16px;height:12px}</style>"
         "<div><span id=old>P</span><br><span id=plain>X</span><b></b>Y<span id=end>Z</span></div>"
         "<div><ruby><span id=base>X</span><rt class=float></rt>Y</ruby><span id=after>Z</span></div>"
         "<div><ruby><span id=read>X</span><rt><b></b>y</rt></ruby><span id=last>Z</span></div>"
         "<div><ruby id=whole>X<rt>y</rt></ruby><b></b><span id=suffix>Z</span></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("old")->x, 0.0f);
        // these glyphs start 6px above the line edge but still share its exclusion.
        for (const char* id : {"plain", "base", "read", "whole"}) {
            SCOPED_TRACE(id);
            EXPECT_FLOAT_EQ(element(id)->x, 16.0f);
        }
        for (const char* id : {"end", "after"}) EXPECT_FLOAT_EQ(element(id)->x, 56.0f);
        for (const char* id : {"last", "suffix"}) EXPECT_FLOAT_EQ(element(id)->x, 36.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyReadingFloatsShareTheBaseLineExclusion) {
    load("<!doctype html><style>"
         "@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/2 Ahem}div{display:flow-root;width:400px}"
         "ruby{ruby-overhang:none}rt{font:10px/1 Ahem}i{float:left;width:10px;height:10px;margin:2px}"
         ".center{text-align:center}.center i{float:right}.tight{width:120px}</style>"
         "<div><ruby id=r><span id=base>ABCDEF</span><rt id=reading><i id=f></i>xyz</rt></ruby><span id=z>Q</span></div>"
         "<div><ruby id=mid>ABCDEF<rt id=mr><span id=head>x</span><i id=mf></i>"
         "<span id=tail>yz</span></rt></ruby><span id=mz>Q</span></div>"
         "<div class=center><ruby id=right>ABCDEF<rt id=rr><i id=rf></i>xyz</rt></ruby></div>"
         "<div class=tight><ruby id=tight>ABCDEF<rt><i id=tf></i>xyz</rt></ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        // the float has a 14px margin box in the containing block, outside the reading line.
        for (const char* id : {"r", "base", "reading", "mid", "mr"}) {
            SCOPED_TRACE(id);
            EXPECT_FLOAT_EQ(element(id)->x, 14.0f);
            EXPECT_FLOAT_EQ(element(id)->width, 120.0f);
        }
        for (const char* id : {"f", "mf"}) EXPECT_FLOAT_EQ(element(id)->x, 2.0f);
        for (const char* id : {"z", "mz"}) EXPECT_FLOAT_EQ(element(id)->x, 134.0f);
        EXPECT_FLOAT_EQ(element("head")->x + element("head")->width, element("tail")->x);
        EXPECT_FLOAT_EQ(element("rf")->x, 388.0f);
        for (const char* id : {"right", "rr"}) EXPECT_FLOAT_EQ(element(id)->x, 133.0f);
        // an already full base line pushes a later float below it.
        EXPECT_FLOAT_EQ(element("tight")->x, 0.0f);
        EXPECT_FLOAT_EQ(element("tf")->y, 42.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyMixedRtlBaseMeasuresItsAtomicChildBeforeReordering) {
    load("<!doctype html><style>"
         "@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/2 Ahem}div{display:flow-root;width:400px;direction:rtl}"
         "rt{font:10px/1 Ahem}i{display:inline-block;width:20px;height:10px}"
         "b{float:right;width:10px;height:10px;margin:2px}</style>"
         "<div><ruby id=r>AB<i id=obj></i>CD<rt id=read>xy</rt></ruby></div>"
         "<div><ruby id=f><span id=base>AB<i id=atom></i>CD</span><rt id=anno><b></b>xy</rt></ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        for (const char* id : {"r", "read", "f", "base", "anno"}) {
            SCOPED_TRACE(id);
            EXPECT_FLOAT_EQ(element(id)->width, 100.0f);
        }
        EXPECT_FLOAT_EQ(element("read")->x, 300.0f);
        EXPECT_FLOAT_EQ(element("obj")->x, 340.0f);
        EXPECT_FLOAT_EQ(element("anno")->x, 286.0f);
        EXPECT_FLOAT_EQ(element("atom")->x, 326.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyMinContentRetainsBreaksInsideNowrapAncestors) {
    load("<!doctype html><html lang=ja><meta charset=utf-8><style>"
         "@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/1 Ahem}div{width:min-content;white-space:nowrap}"
         ".wrap{white-space:normal}ruby{ruby-overhang:none}rt{font:10px/1 Ahem}"
         "#max{width:max-content}#fixed{width:20px}</style>"
         "<div id=restored>前<ruby class=wrap>一二三四</ruby>後</div>"
         "<div id=inner>前<ruby><span class=wrap>一二三四</span></ruby>後</div>"
         "<div id=outer>前<span><ruby class=wrap>一二三四</ruby></span>後</div>"
         "<div id=latin>Q<ruby class=wrap>A B C</ruby>Z</div>"
         "<div id=plain><span class=wrap>A B C</span></div>"
         "<div id=seam><span class=wrap>一</span><span class=wrap>二</span></div>"
         "<div id=joined><b>Q</b> <ruby class=wrap>一二</ruby> <b>Z</b></div>"
         "<div id=wbr>Q<ruby>AB<wbr>CD</ruby>Z</div>"
         "<div id=parallel><ruby class=wrap>一二<rt>x</rt>三四<rt>y</rt></ruby></div>"
         "<div id=inherited>前<ruby>一二三四</ruby>後</div>"
         "<div id=max>前<ruby class=wrap>一二三四</ruby>後</div>"
         "<div id=fixed>前<ruby class=wrap>一二三四</ruby>後</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        for (const char* id : {"restored", "inner", "outer", "latin", "seam", "parallel"}) {
            SCOPED_TRACE(id);
            EXPECT_FLOAT_EQ(element(id)->width, 40.0f);
        }
        EXPECT_FLOAT_EQ(element("plain")->width, 20.0f);
        EXPECT_FLOAT_EQ(element("joined")->width, 60.0f);
        EXPECT_FLOAT_EQ(element("wbr")->width, 60.0f);
        EXPECT_FLOAT_EQ(element("inherited")->width, 120.0f);
        EXPECT_FLOAT_EQ(element("max")->width, 120.0f);
        EXPECT_FLOAT_EQ(element("fixed")->width, 20.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyIntrinsicColumnsMeasureSpacesOnTheWholeBaseLine) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/3 Ahem}div{width:max-content}rt{font:10px/1 Ahem}"
         "ruby{ruby-overhang:none}#keep{width:min-content;white-space:nowrap}</style>"
         "<div id=left><ruby>AB <rt>x</rt>CD<rt>y</rt></ruby></div>"
         "<div id=right><ruby>AB<rt>x</rt> CD<rt>y</rt></ruby></div>"
         "<div id=both><ruby>AB <rt>x</rt> CD<rt>y</rt></ruby></div>"
         "<div id=keep><ruby>AB<rt>x</rt><span> CD</span><rt>y</rt></ruby></div>"
         "<div id=wide><ruby>AB <rt>abcdefg</rt>CD<rt>y</rt></ruby></div>"
         "<div id=dominant>Q <ruby> AB<rt>abcdefg</rt>CD<rt>xyzpqrs</rt></ruby> Z</div>"
         "<div id=leading style='width:min-content'>前<ruby style='white-space:nowrap'> 一</ruby>後</div>"
         "<div id=end style='width:min-content'>前<ruby style='white-space:nowrap'>一 </ruby>後</div>"
         "<div id=outer>Q<ruby> AB<rt>x</rt>CD <rt>y</rt></ruby>Z</div>"
         "<div id=repeat>Q <ruby> AB<rt>x</rt>CD <rt>y</rt></ruby> Z</div>"
         "<div id=shared style='width:min-content;white-space:nowrap'>Q "
         "<ruby style='white-space:normal'> AB <rt></rt> CD <rt></rt></ruby> Z</div>"
         "<div id=trim><ruby> AB<rt>x</rt>CD <rt>y</rt></ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        for (const char* id : {"left", "right", "both", "keep"}) {
            SCOPED_TRACE(id);
            DomElement* row = element(id);
            EXPECT_FLOAT_EQ(row->first_child->width, 100.0f);
            EXPECT_FLOAT_EQ(row->width, row->first_child->width);
        }
        EXPECT_FLOAT_EQ(element("wide")->width, 110.0f);
        EXPECT_FLOAT_EQ(element("dominant")->width, 220.0f);
        EXPECT_FLOAT_EQ(element("leading")->width, 60.0f);
        EXPECT_FLOAT_EQ(element("end")->width, 40.0f);
        EXPECT_FLOAT_EQ(element("outer")->width, 160.0f);
        EXPECT_FLOAT_EQ(element("repeat")->width, 160.0f);
        EXPECT_FLOAT_EQ(element("shared")->width, 80.0f);
        EXPECT_FLOAT_EQ(element("trim")->width, 80.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyAnonymousColumnsShareIntrinsicAndUsedWidthsAfterRecascade) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/2 Ahem}b{display:ruby-base;font-weight:normal}"
         "div{width:max-content;ruby-overhang:none}i{display:ruby-text;font:20px/2 Ahem}"
         "span{display:contents}</style>"
         "<div id=row><b>X</b> <i id=reading>YY</i></div>"
         "<div id=flat><b>X</b><span><i id=inner>YY</i></span></div>");
    DomElement* inner = element("inner");
    ASSERT_NE(inner, nullptr);
    DomNode* source = inner->first_child;
    struct Sample { const char* style; float advance; };
    const Sample samples[] = {{"font-size:20px", 40.0f}, {"font-size:30px", 60.0f},
        {"display:none", 20.0f}, {"font-size:20px", 40.0f}};
    for (const Sample& sample : samples) {
        SCOPED_TRACE(sample.style);
        ASSERT_TRUE(inner->set_attribute("style", sample.style));
        ASSERT_TRUE(element("reading")->set_attribute("style", sample.style));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        for (DomElement* row : {element("row"), element("flat")}) {
            ASSERT_NE(row, nullptr);
            EXPECT_FLOAT_EQ(row->width, sample.advance);
            EXPECT_FLOAT_EQ(row->first_child->as_element()->width, sample.advance);
        }
        EXPECT_EQ(inner->first_child.get(), source);
    }
}

TEST_F(DynamicLayoutTest, RubyInterlevelSpacesAndEmptyBasesPreserveInlineBoundaries) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/2 Ahem}b{display:ruby-base;font-weight:normal}"
         "div{width:min-content}ruby,div{ruby-overhang:none}i{display:ruby-text;font:20px/2 Ahem}</style>"
         "<div id=tight>Q<ruby><b>X</b><i>YY</i></ruby>Z</div>"
         "<div id=spaced>Q<ruby><b>X</b> <i>YY</i></ruby>Z</div>"
         "<div id=generated>Q<b>X</b> <i>YY</i>Z</div>"
         "<div style='width:200px'>Q<ruby><b id=empty></b><i id=reading>YY</i></ruby>Z</div>"
         "<div style='width:200px'>Q<b id=base></b><i id=annotation>YY</i>Z</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        for (const char* id : {"tight", "spaced", "generated"}) {
            SCOPED_TRACE(id);
            EXPECT_FLOAT_EQ(element(id)->width, 80.0f);
            EXPECT_FLOAT_EQ(element(id)->height, 40.0f);
        }
        for (const char* id : {"empty", "reading", "base", "annotation"}) {
            SCOPED_TRACE(id);
            EXPECT_FLOAT_EQ(element(id)->x, 20.0f);
            EXPECT_FLOAT_EQ(element(id)->width, 40.0f);
        }
    }
}

TEST_F(DynamicLayoutTest, RubyEmptyBasesContributeBeforeReadingPlacement) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/1 Ahem}rb{display:ruby-base}rt{font:10px/1 Ahem}"
         ".under{ruby-position:under}#zero,#tiny{font-size:0}</style>"
         "<div id=over>A<ruby><rb id=first></rb><rt id=top>x</rt></ruby>B</div>"
         "<div id=under>A<ruby class=under><rb id=second></rb><rt id=bottom>x</rt></ruby>B</div>"
         "<div id=point>A<ruby><rb id=zero></rb><rt id=above>x</rt></ruby>B</div>"
         "<div>A<ruby class=under><rb id=tiny>T</rb><rt id=below>x</rt></ruby>B</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        // a short line needs the actual base extent before deciding whether to add leading.
        for (const char* id : {"over", "under"}) EXPECT_FLOAT_EQ(element(id)->height, 30.0f);
        EXPECT_FLOAT_EQ(element("top")->y + 10.0f, element("first")->y);
        EXPECT_FLOAT_EQ(element("bottom")->y, element("second")->y + 20.0f);
        EXPECT_FLOAT_EQ(element("point")->height, 20.0f);
        EXPECT_FLOAT_EQ(element("zero")->height, 0.0f);
        EXPECT_FLOAT_EQ(element("zero")->y, 16.0f);
        EXPECT_FLOAT_EQ(element("above")->y + 10.0f, element("zero")->y);
        EXPECT_FLOAT_EQ(element("tiny")->y, 16.0f);
        EXPECT_FLOAT_EQ(element("below")->y, element("tiny")->y);
    }
}

TEST_F(DynamicLayoutTest, RubyMissingBaseUsesTheSameFontBoxAsAnEmptyBase) {
    load("<!doctype html><style>@font-face{font-family:Test;src:url('../test/layout/data/font/Roboto-Regular.ttf')}"
         "@font-face{font-family:SerifTest;src:url('../test/layout/data/font/LiberationSerif-Regular.ttf')}"
         "body{margin:0;font:20px/1 Test}#large{font:64px/3 SerifTest}rb{display:ruby-base}rt{font-size:50%}"
         ".under{ruby-position:under; padding:6px 0 4px; border:3px solid}#tall{line-height:3}</style>"
         "<div id=one>A<ruby><rt id=missing>x</rt></ruby></div>"
         "<div id=two>A<ruby><rb></rb><rt id=present>x</rt></ruby></div>"
         "<div id=tall>A<ruby class=under><rt id=lower>x</rt></ruby>"
         "<ruby class=under><rb></rb><rt id=reference>x</rt></ruby></div>"
         "<div id=large>A<ruby><rt id=anonymous>x</rt></ruby>"
         "<ruby><rb></rb><rt id=explicit>x</rt></ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        // the source cell includes internal leading. Both stacks use the same typographic edges.
        EXPECT_FLOAT_EQ(element("one")->height, element("two")->height);
        EXPECT_FLOAT_EQ(element("missing")->y, element("present")->y);
        EXPECT_FLOAT_EQ(element("lower")->y, element("reference")->y);
        EXPECT_FLOAT_EQ(element("anonymous")->y, element("explicit")->y);
    }
}

TEST_F(DynamicLayoutTest, RubyEmptyBaseKeepsNormalLeadingWhenSizingTheLine) {
    load("<!doctype html><style>@font-face{font-family:Test;src:url('../test/layout/data/font/LiberationSerif-Regular.ttf')}"
         "@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:16px Test}rb{display:ruby-base}rt{font:8px/1 Ahem}"
         ".under{ruby-position:under}#room,#own rb{line-height:3}</style>"
         "<div id=bare>X</div>"
         "<div id=missing><ruby><rt>x</rt></ruby> X</div>"
         "<div id=present><ruby class=under><rb></rb><rt>x</rt></ruby> X</div>"
         "<div id=room><ruby><rt>x</rt></ruby> X</div>"
         "<div id=own><ruby><rb></rb><rt>x</rt></ruby> X</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        // an empty normal line uses the primary font strut. Explicit leading can host the reading.
        for (const char* id : {"missing", "present"})
            EXPECT_FLOAT_EQ(element(id)->height, element("bare")->height + 8.0f);
        EXPECT_FLOAT_EQ(element("room")->height, 48.0f);
        EXPECT_FLOAT_EQ(element("own")->height, 48.0f);
    }
}

TEST_F(DynamicLayoutTest, NestedRubyEmptyBasesRetainTheirAdvanceAndStackInsideOut) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/2 Ahem}ruby,div{ruby-overhang:none}"
         "i{display:ruby-text;font:20px/2 Ahem}</style>"
         "<div><ruby><span>Q<i>YY</i></span></ruby><span id=tail>Z</span></div>"
         "<div><ruby><span>Q<ruby><i>YY</i></ruby></span></ruby><span id=tailRef>Z</span></div>"
         "<div><ruby><span>Q<i id=inner>YY</i></span><i id=outer>A</i></ruby></div>"
         "<div><ruby><span>Q<ruby><i id=innerRef>YY</i></ruby></span><i id=outerRef>A</i></ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("tail")->x, 60.0f);
        EXPECT_FLOAT_EQ(element("tailRef")->x, 60.0f);
        EXPECT_FLOAT_EQ(element("inner")->y, element("innerRef")->y);
        EXPECT_FLOAT_EQ(element("outer")->y, element("outerRef")->y);
        EXPECT_FLOAT_EQ(element("outer")->y + element("outer")->height, element("inner")->y);
    }
}

TEST_F(DynamicLayoutTest, RubyGeneratedReadingsUseBoxTextWithoutChangingDomText) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/2 Ahem}div,ruby{ruby-overhang:none}"
         "i,a::after,a::before{display:ruby-text;font:20px/2 Ahem}"
         ".after::after,.before::before{content:'YY'}</style>"
         "<div><a class=after id=after>Q</a><span id=afterTail>Z</span></div>"
         "<div><a class=before id=before>Q</a><span id=beforeTail>Z</span></div>"
         "<div><span>Q<i>YY</i></span><span id=control>Z</span></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("control")->x, 60.0f);
        EXPECT_FLOAT_EQ(element("afterTail")->x, element("control")->x);
        EXPECT_FLOAT_EQ(element("beforeTail")->x, element("control")->x);
        for (const char* id : {"before", "after"}) {
            SCOPED_TRACE(id);
            DomElement* owner = element(id);
            ASSERT_NE(owner, nullptr);
            StrBuf* source = strbuf_new();
            ASSERT_NE(source, nullptr);
            dom_collect_text_content(owner, source);
            EXPECT_STREQ(source->str, "Q");
            strbuf_free(source);
        }
    }
}

TEST_F(DynamicLayoutTest, RubyTextOutsideRubyKeepsItsDefaultLineHeight) {
    load("<!doctype html><style>"
         "@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/0.5 Ahem}</style>"
         "<div id=row><rt id=orphan>X</rt></div>"
         "<div id=control><span style='line-height:normal'>X</span></div>");
    struct Case { const char* style; const char* computed; float height; } cases[] = {
        {"", "normal", 20.0f}, {"line-height:inherit", "10px", 10.0f},
        {"line-height:30px", "30px", 30.0f}, {"", "normal", 20.0f}
    };
    for (const Case& entry : cases) {
        ASSERT_TRUE(element("orphan")->set_attribute("style", entry.style));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        char computed[32];
        ASSERT_TRUE(css_prop_serialize_computed(element("orphan"), CSS_PROPERTY_LINE_HEIGHT, 0,
            computed, sizeof(computed)));
        EXPECT_STREQ(computed, entry.computed) << entry.style;
        EXPECT_FLOAT_EQ(element("row")->height, entry.height) << entry.style;
        EXPECT_FLOAT_EQ(element("control")->height, 20.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyFirstLineCanOnlyBorrowLeadingAboveItsBase) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:16px/20px Ahem}div{border:1px solid}rt{font:8px/1 Ahem}"
         "#pad{padding-top:6px}#room{line-height:32px}</style>"
         "<div id=bare><ruby>X<rt id=r1>Y</rt></ruby></div>"
         "<div id=pad><ruby>X<rt id=r2>Y</rt></ruby></div>"
         "<div id=room><ruby>X<rt id=r3>Y</rt></ruby></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        // only the upper two pixels of the 20px strut can host this reading.
        EXPECT_FLOAT_EQ(element("bare")->height, 28.0f);
        EXPECT_FLOAT_EQ(element("pad")->height, 28.0f);
        EXPECT_FLOAT_EQ(element("room")->height, 34.0f);
        for (const char* id : {"r1", "r2", "r3"}) EXPECT_FLOAT_EQ(element(id)->y, 1.0f);
    }
}

TEST_F(DynamicLayoutTest, RubyNormalLeadingKeepsFallbackDescentBelowAnOverReading) {
    load("<!doctype html><style>"
         "@font-face{font-family:Mix;src:url('../test/layout/data/font/Ahem.ttf')}"
         "@font-face{font-family:Mix;src:url('../test/layout/data/font/NotoSansSC-Subset.otf');"
         "unicode-range:U+3000-30FF}"
         "body{margin:0;font:60px Mix}div{border:1px solid}i{display:inline-block;width:1px;height:1px}"
         "</style><div id=plain><ruby>あ</ruby><i id=p></i></div>"
         "<div id=latin><ruby>A<rt id=r1>B</rt></ruby><i id=a></i></div>"
         "<div id=mixed><ruby>あ<rt id=r2>B</rt></ruby><i id=b></i></div>"
         "<div id=kana><ruby>あ<rt id=r3>い</rt></ruby><i id=c></i></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        auto descent = [&](const char* line, const char* marker) {
            DomElement* baseline = element(marker);
            return element(line)->height - baseline->y - baseline->height;
        };
        EXPECT_GT(descent("plain", "p"), descent("latin", "a"));
        EXPECT_FLOAT_EQ(descent("plain", "p"), descent("mixed", "b"));
        // extra space below the alphabetic baseline cannot hold an over reading.
        EXPECT_FLOAT_EQ(element("r1")->y, element("r2")->y);
        EXPECT_FLOAT_EQ(element("a")->y, element("b")->y);
        // the reading's source box retains its primary cell while its own
        // fallback face has less descent on the side facing the base.
        EXPECT_FLOAT_EQ(element("r3")->height, element("r2")->height);
        EXPECT_LT(element("c")->y, element("b")->y);
        EXPECT_FLOAT_EQ(descent("plain", "p"), descent("kana", "c"));
    }
}

TEST_F(DynamicLayoutTest, JustificationSharesCharacterGapsAcrossInlineRuns) {
    EXPECT_EQ(count_justify_opportunities("仮 名", sizeof("仮 名") - 1), 2);
    load("<!doctype html><style>body{margin:0;font:16px/1 sans-serif}"
         "div{width:240px;text-align-last:justify}</style>"
         "<div><span id='a'>仮</span><span id='b'>名</span><rt id='c'>が</rt><rt id='d'>な</rt></div>"
         "<div style='text-justify:inter-word'><span id='left'>仮</span><span id='right'>名</span></div>");
    float advance = (240.0f - element("d")->width) / 3.0f;
    for (const char* id : {"a", "b", "c"}) {
        EXPECT_NEAR(element(id)->width, advance, 0.1f) << id;
    }
    EXPECT_NEAR(element("d")->x, 3.0f * advance, 0.1f);
    EXPECT_FLOAT_EQ(element("left")->width, element("right")->x);
    EXPECT_LT(element("right")->x + element("right")->width, 240.0f);
}

TEST_F(DynamicLayoutTest, DefaultFocusOutlineAppliesToDialogWithoutTabindex) {
    load("<!doctype html><dialog id='dialog' open>Dialog</dialog>");
    DomElement* dialog = element("dialog");
    ASSERT_NE(dialog, nullptr);
    apply_focus_visible(dialog);
    ASSERT_NE(dialog->boundary(), nullptr);
    ASSERT_NE(dialog->boundary()->outline, nullptr);
    EXPECT_EQ(dialog->boundary()->outline->style, CSS_VALUE_SOLID);
}

TEST_F(DynamicLayoutTest, DefaultTextFieldFocusOutlineTouchesBorder) {
    load("<!doctype html><input id='field'>");
    DomElement* field = element("field");
    ASSERT_NE(field, nullptr);
    apply_focus_visible(field);
    ASSERT_NE(field->boundary(), nullptr);
    const OutlineProp* outline = field->boundary()->outline;
    ASSERT_NE(outline, nullptr);
    EXPECT_FLOAT_EQ(outline->width, 1.0f);
    EXPECT_FLOAT_EQ(outline->offset, 0.0f);
}

TEST_F(DynamicLayoutTest, ExplicitGridImagesAdmitTheirSurfaceAndReselectAfterMutation) {
    load("<!doctype html><style>body{margin:0}#grid{display:grid;"
         "width:160px;height:60px;grid-template-columns:80px 80px}"
         "#image{width:80px;height:60px}</style><div id='grid'><div></div>"
         "<img id='image' src=\"data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' "
         "width='4' height='3'/%3E\"></div>");
    DomElement* image = element("image");
    ASSERT_NE(image, nullptr);
    ASSERT_TRUE(image->embed);
    ASSERT_NE(image->embedp()->img, nullptr);
    EXPECT_EQ(image->embedp()->img->format, IMAGE_FORMAT_SVG);
    EXPECT_FLOAT_EQ(image->x, 80.0f);
    EXPECT_FLOAT_EQ(image->width, 80.0f);
    EXPECT_FLOAT_EQ(image->height, 60.0f);

    const char* changed = "data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' "
        "width='8' height='6'/%3E";
    ASSERT_TRUE(image->set_attribute("src", changed));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    ASSERT_NE(image->embedp()->img, nullptr);
    ASSERT_NE(image->embedp()->selected_image_source, nullptr);
    EXPECT_STREQ(image->embedp()->selected_image_source, changed);
    EXPECT_FLOAT_EQ(image->width, 80.0f);
    EXPECT_FLOAT_EQ(image->height, 60.0f);
}

TEST_F(DynamicLayoutTest, StylesheetRelKeywordsAreCaseInsensitiveHtmlTokens) {
    EXPECT_TRUE(radiant_html_has_token(" preload\tSTYLESHEET\r\n", "stylesheet"));
    EXPECT_TRUE(radiant_html_has_token("stylesheet\fpreload", "stylesheet"));
    EXPECT_FALSE(radiant_html_has_token("notstylesheet", "stylesheet"));
    EXPECT_FALSE(radiant_html_has_token("stylesheet\vpreload", "stylesheet"));
    EXPECT_FALSE(radiant_html_has_token(nullptr, "stylesheet"));
    ASSERT_EQ(write_text_file_atomic("temp/token_stylesheet.css",
        "#sample{width:600px}"), 0);
    ASSERT_EQ(write_text_file_atomic("temp/token_not_stylesheet.css",
        "#sample{width:8px}"), 0);
    load("<!doctype html><style>#sample{width:40px}</style>"
         "<link rel='preload\tSTYLESHEET\n' href='token_stylesheet.css'>"
         "<link rel='notstylesheet' href='token_not_stylesheet.css'>"
         "<div id='sample'>Visible content</div>");
    ASSERT_NE(element("sample"), nullptr);
    EXPECT_FLOAT_EQ(element("sample")->width, 600.0f);
}

TEST_F(DynamicLayoutTest, ExportQueuesOrdinaryNetworkImagesBeforeInitialLayout) {
    const char* image_url = "https://example.test/radiant-export-ready.svg";
    const char* svg = "<svg xmlns='http://www.w3.org/2000/svg' width='73' height='41'>"
        "<rect width='73' height='41' fill='red'/></svg>";
    EnhancedFileCache* cache = enhanced_cache_create(host_path_dir(HOST_PATH_CACHE, "cache"),
        1024 * 1024, 10);
    ASSERT_NE(cache, nullptr);
    lam::Temp<char> cached_path(enhanced_cache_store(cache, image_url, svg, strlen(svg), nullptr));
    enhanced_cache_destroy(cache);
    ASSERT_NE(cached_path.get(), nullptr);
    struct Case { const char* markup; float width; float height; bool background = false; };
    const Case cases[] = {
        {"<img id='image' src='radiant-export-ready.svg'>", 73.0f, 41.0f},
        {"<video id='image' width='146' height='82' poster='radiant-export-ready.svg'></video>", 146.0f, 82.0f},
        {"<video id='image' poster='radiant-export-ready.svg'></video>", 73.0f, 41.0f},
        {"<video id='image' style='max-height:20.5px' poster='radiant-export-ready.svg'></video>", 36.5f, 20.5f},
        {"<video id='image' style='contain:size;contain-intrinsic-size:32px 48px' poster='radiant-export-ready.svg'></video>", 32.0f, 48.0f},
        {"<div id='image' style='width:73px;height:41px;background-image:url(radiant-export-ready.svg)'></div>", 73.0f, 41.0f, true},
        {"<style>#image{width:73px;height:41px;background-image:url(radiant-export-ready.svg)}</style><div id='image'></div>", 73.0f, 41.0f, true},
        {"<style>#image{width:73px;height:41px;--hero:url(radiant-export-ready.svg);background-image:var(--hero)}</style><div id='image'></div>", 73.0f, 41.0f, true},
        {"<style>#image{width:73px;height:41px;background-image:image-set(\"radiant-export-ready.svg\" type(\"image/svg+xml\") 1x)}</style><div id='image'></div>", 73.0f, 41.0f, true},
        {"<style>#image{width:73px;height:41px}#image::before{content:'';display:block;width:73px;height:41px;background-image:url(radiant-export-ready.svg)}</style><div id='image'></div>", 73.0f, 41.0f, true}
    };
    for (const Case& entry : cases) {
        SCOPED_TRACE(entry.markup);
        StrBuf* html = strbuf_create("<!doctype html><base href='https://example.test/'>"
            "<style>body{margin:0}</style>");
        strbuf_append_str(html, entry.markup);
        ASSERT_EQ(write_text_file_atomic("temp/export_network_image.html", html->str), 0);
        strbuf_free(html);
        struct SessionGuard {
            RenderExportSession value = {};
            ~SessionGuard() { render_export_session_finish(&value); }
        } session;
        ASSERT_TRUE(render_export_session_begin(&session.value, "temp/export_network_image.html",
            1200, 800, 1200, 800, 1.0f, false, false, 1.0f, false));
        DomDocument* exported = session.value.document.get();
        ASSERT_NE(exported, nullptr);
        DomElement* image = dom_find_element_by_id(exported->root, "image");
        ASSERT_NE(image, nullptr);
        EXPECT_FLOAT_EQ(image->width, entry.width);
        EXPECT_FLOAT_EQ(image->height, entry.height);
        if (entry.background) {
            EXPECT_NE(exported->resource_manager, nullptr);
            NetworkResource* resource = resource_manager_find(exported->resource_manager, image_url);
            EXPECT_NE(resource, nullptr);
            if (resource) EXPECT_EQ(resource->state, STATE_CACHED);
            EXPECT_NE(load_document_image(exported, session.value.ui_context, image_url), nullptr);
        } else {
            ASSERT_NE(image->embed, nullptr);
            EXPECT_NE(image->tag_id == MARKUP_NAME_VIDEO
                ? image->embed->poster.get() : image->embed->img.get(), nullptr);
        }
        EXPECT_DOUBLE_EQ(exported->js.virtual_clock_ms, 0.0);
        EXPECT_TRUE(render_export_session_finish(&session.value));
    }
    file_delete(cached_path.get());
}

TEST_F(DynamicLayoutTest, AlternateLinkedStylesheetRemainsAvailableButInactive) {
    ASSERT_EQ(write_text_file_atomic("temp/alternate_stylesheet.css",
        "#sample{width:8px}"), 0);
    load("<!doctype html><style>#sample{width:600px}</style>"
         "<link id='theme' rel='alternate stylesheet' title='Dark' href='alternate_stylesheet.css'>"
         "<div id='sample'>Visible content</div>");
    ASSERT_NE(element("sample"), nullptr);
    EXPECT_FLOAT_EQ(element("sample")->width, 600.0f);
    CssStylesheet* alternate = nullptr;
    for (int i = 0; i < document->stylesheet_count; i++) {
        if (document->stylesheets[i]->owner_element == element("theme")) {
            alternate = document->stylesheets[i];
        }
    }
    ASSERT_NE(alternate, nullptr);
    EXPECT_TRUE(alternate->disabled);
    alternate->disabled = false;
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    EXPECT_FLOAT_EQ(element("sample")->width, 8.0f);
}

TEST_F(DynamicLayoutTest, BorderStyleLonghandsDefaultToTheCurrentTextColor) {
    load("<!doctype html><style>body{color:red}.changed{color:blue}"
         "ruby{display:block ruby;border-width:3px 1px 7px 5px;border-style:solid}"
         "#box{border-left-color:transparent;border-right-color:lime}"
         "#logical{border-inline-start-style:solid;color:purple}</style>"
         "<div id=parent><ruby id=box>X<rt>Y</rt></ruby><div id=logical></div></div>");
    for (bool changed : {false, true, false}) {
        ASSERT_TRUE(element("parent")->set_attribute("class", changed ? "changed" : ""));
        radiant_recascade_document(document);
        for (bool retained : {false, true}) {
            layout_html_doc(&ui, document, retained);
            const BorderProp* border = element("box")->boundary()->border;
            ASSERT_NE(border, nullptr);
            EXPECT_EQ(border->top_color.a, 255);
            EXPECT_EQ(border->top_color.r, changed ? 0 : 255);
            EXPECT_EQ(border->top_color.b, changed ? 255 : 0);
            EXPECT_EQ(border->bottom_color.c, border->top_color.c);
            EXPECT_EQ(border->left_color.a, 0);
            EXPECT_EQ(border->right_color.g, 255);
            const BorderProp* logical = element("logical")->boundary()->border;
            ASSERT_NE(logical, nullptr);
            EXPECT_EQ(logical->left_color.r, 128);
            EXPECT_EQ(logical->left_color.b, 128);
        }
    }
}

TEST_F(DynamicLayoutTest, BackgroundColorWideKeywordsUseTransparentInitialValue) {
    load("<!doctype html><style>body{margin:0;background:#123456}"
         ".sample{width:100px;height:40px;background:red}"
         "#initial{background-color:initial}#unset{background-color:unset}"
         "#shorthand{background:initial}#inherited{background-color:inherit}"
         "#image{background-image:url(data:image/svg+xml,%3Csvg%20xmlns%3D%22http%3A%2F%2Fwww.w3.org%2F2000%2Fsvg%22%2F%3E);"
         "background-color:initial}"
         "</style><div id='initial' class='sample'></div>"
         "<div id='unset' class='sample'></div><div id='shorthand' class='sample'></div>"
         "<div id='inherited' class='sample'></div><div id='image' class='sample'></div>");
    for (const char* id : {"initial", "unset", "shorthand", "image"}) {
        SCOPED_TRACE(id);
        DomElement* sample = element(id);
        ASSERT_NE(sample, nullptr);
        ASSERT_NE(sample->boundary()->background, nullptr);
        EXPECT_EQ(sample->boundary()->background->color.a, 0);
    }
    ASSERT_NE(element("image")->boundary()->background->image, nullptr);
    Color inherited = element("inherited")->boundary()->background->color;
    EXPECT_EQ(inherited.r, 0x12);
    EXPECT_EQ(inherited.g, 0x34);
    EXPECT_EQ(inherited.b, 0x56);
    EXPECT_EQ(inherited.a, 255);
}

TEST_F(DynamicLayoutTest, DesktopViewportRetainsHostGeometryWithNumericMeta) {
    load("<!doctype html><meta name='viewport' content='width=480,height=320'>"
         "<style>@property --registered-size{syntax:'<length>';inherits:true;initial-value:1px}"
         ":root{--registered-size:50vw}body{margin:0}#sample{width:100vw;height:50vh}"
         "#registered{width:var(--registered-size)}"
         "#query{height:20px}@media(min-width:1000px){#query{height:40px}}"
         "</style><div id='sample'></div><div id='query'></div><div id='registered'></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_EQ(document->viewport.width, 480);
    EXPECT_EQ(document->viewport.height, 320);
    ASSERT_NE(element("sample"), nullptr);
    for (float width : {1200.0f, 800.0f}) {
        ui.viewport_width = width;
        ui.viewport_height = 600.0f;
        layout_html_doc(&ui, document, false);
        EXPECT_FLOAT_EQ(document->root->width, width);
        EXPECT_FLOAT_EQ(element("sample")->width, width);
        EXPECT_FLOAT_EQ(element("sample")->height, 300.0f);
        EXPECT_FLOAT_EQ(element("registered")->width, width * 0.5f);
        EXPECT_FLOAT_EQ(element("query")->height, width >= 1000.0f ? 40.0f : 20.0f);
    }
    document->viewport.width = 2000;
    document->viewport.height = 2000;
    layout_html_doc(&ui, document, false);
    EXPECT_FLOAT_EQ(element("sample")->width, 800.0f);
    EXPECT_FLOAT_EQ(element("sample")->height, 300.0f);
}

TEST_F(DynamicLayoutTest, RetainedResizeRestoresFlexAndGridAfterMediaQueryStopsMatching) {
    load("<!doctype html><style>body{margin:0}"
         "#flex{display:flex}#flex>div,#grid>div{width:40px;height:30px}"
         "#grid{display:grid}"
         "@media(max-width:700px){#flex{flex-direction:column-reverse;gap:8px}"
         "#grid{grid-template-columns:50px 50px;column-gap:6px}}</style>"
         "<div id='flex'><div id='flex-a'></div><div id='flex-b'></div></div>"
         "<div id='grid'><div id='grid-a'></div><div id='grid-b'></div></div>");

    DomElement* flex_a = element("flex-a");
    DomElement* flex_b = element("flex-b");
    DomElement* grid_a = element("grid-a");
    DomElement* grid_b = element("grid-b");
    ASSERT_TRUE(flex_a && flex_b && grid_a && grid_b);
    for (float width : {1200.0f, 640.0f, 620.0f, 1200.0f, 640.0f, 1200.0f}) {
        SCOPED_TRACE(width);
        ui.viewport_width = width;
        ASSERT_TRUE(layout_update_document(&ui, document));
        bool narrow = width <= 700.0f;
        EXPECT_FLOAT_EQ(flex_b->x - flex_a->x, narrow ? 0.0f : 40.0f);
        EXPECT_FLOAT_EQ(flex_b->y - flex_a->y, narrow ? -38.0f : 0.0f);
        EXPECT_FLOAT_EQ(grid_b->x - grid_a->x, narrow ? 56.0f : 0.0f);
        EXPECT_FLOAT_EQ(grid_b->y - grid_a->y, narrow ? 0.0f : 30.0f);
    }
}

TEST_F(DynamicLayoutTest, DisabledLinkedThemeKeepsItsImportedRulesInactiveUntilEnabled) {
    ASSERT_EQ(write_text_file_atomic("temp/disabled_theme_import.css",
        "#sample{width:8px}"), 0);
    ASSERT_EQ(write_text_file_atomic("temp/disabled_theme.css",
        "@import 'disabled_theme_import.css';body{background:#202124}"), 0);
    load("<!doctype html><html><head><style>body{margin:0;background:white}"
         "#sample{width:600px;height:40px}</style>"
         "<link id='theme' rel='stylesheet' disabled href='disabled_theme.css'>"
         "</head><body id='body'><div id='sample'>Visible content</div></body></html>");
    ASSERT_NE(document, nullptr);
    DomElement* sample = element("sample");
    DomElement* body = element("body");
    DomElement* link = element("theme");
    ASSERT_TRUE(sample && body && link);
    EXPECT_FLOAT_EQ(sample->width, 600.0f);
    ASSERT_NE(body->boundary()->background, nullptr);
    EXPECT_EQ(body->boundary()->background->color.r, 255);
    CssStylesheet* theme = nullptr;
    for (int i = 0; i < document->stylesheet_count; i++) {
        CssStylesheet* sheet = document->stylesheets[i];
        if (sheet->owner_element == link && !sheet->is_import_child) theme = sheet;
    }
    ASSERT_NE(theme, nullptr);
    EXPECT_TRUE(theme->disabled);

    theme->disabled = false;
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    EXPECT_FLOAT_EQ(sample->width, 8.0f);
    EXPECT_EQ(body->boundary()->background->color.r, 32);

    theme->disabled = true;
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    EXPECT_FLOAT_EQ(sample->width, 600.0f);
    EXPECT_EQ(body->boundary()->background->color.r, 255);
}

TEST_F(DynamicLayoutTest, DisabledLinkAttributeUsesBooleanPresence) {
    ASSERT_EQ(write_text_file_atomic("temp/disabled_theme_boolean.css",
        "#sample{width:8px}"), 0);
    load("<!doctype html><style>#sample{width:600px}</style>"
         "<link rel='stylesheet' disabled='false' href='disabled_theme_boolean.css'>"
         "<div id='sample'>Visible content</div>");
    ASSERT_NE(element("sample"), nullptr);
    EXPECT_FLOAT_EQ(element("sample")->width, 600.0f);
}

TEST_F(DynamicLayoutTest, GridPlacementDoesNotSuppressColumnFlexContent) {
    load("<!doctype html><style>body{margin:0;font:16px/24px Arial}"
         "#parent{width:600px;display:flex;flex-direction:column}"
         "#subject{grid-area:content}h3{margin:0;font:40px/48px Arial}"
         "</style><div id='parent'><h3>Documentation</h3><div id='subject'>"
         "Find tutorials, user guides, code samples and API references."
         "</div></div>");
    DomElement* subject = element("subject");
    ASSERT_NE(subject, nullptr);
    EXPECT_EQ(subject->parent_item_kind(), DomElement::PARENT_ITEM_FLEX);
    EXPECT_FLOAT_EQ(subject->width, 600.0f);
    EXPECT_GT(subject->height, 0.0f);
    ASSERT_NE(subject->first_child, nullptr);
    EXPECT_GT(subject->first_child->width, 100.0f);
}

TEST_F(DynamicLayoutTest, ParentFormattingContextOwnsItemRoleAcrossRelayout) {
    load("<!doctype html><style>body{margin:0}"
         "#parent{display:flex;width:600px;height:80px;grid-template-columns:200px 400px}"
         "#first{grid-area:1/1;flex:1 1 0%;min-width:0}"
         "#second{grid-area:1/2;flex:2 1 0%;min-width:0}"
         "</style><div id='parent'><div id='first'>First</div>"
         "<div id='second'>Second</div></div>");
    DomElement* parent = element("parent");
    DomElement* first = element("first");
    DomElement* second = element("second");
    ASSERT_TRUE(parent && first && second);
    for (int pass = 0; pass < 4; pass++) {
        bool grid = pass % 2 != 0;
        parent->set_attribute("style", grid ? "display:grid" : "display:flex");
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        SCOPED_TRACE(pass);
        EXPECT_EQ(first->parent_item_kind(), grid ? DomElement::PARENT_ITEM_GRID
            : DomElement::PARENT_ITEM_FLEX);
        EXPECT_FLOAT_EQ(first->width, 200.0f);
        EXPECT_FLOAT_EQ(second->width, 400.0f);
        EXPECT_FLOAT_EQ(first->height, 80.0f);
        EXPECT_FLOAT_EQ(second->height, 80.0f);
    }
}

TEST_F(DynamicLayoutTest, LegacyClipBoundsOwnPaintDescendantsAndNativeHits) {
    load("<!doctype html><style>html,body{margin:0;background:white}"
         "#box{position:absolute;left:20px;top:20px;width:100px;height:80px;"
         "background:red;clip:rect(10px,60px,50px,20px)}"
         "#child{position:absolute;left:25px;top:15px;width:10px;height:10px;"
         "background:blue;z-index:1}</style><div id='box'><div id='child'></div></div>");
    ASSERT_NE(document, nullptr);
    DomElement* box = element("box");
    ASSERT_NE(box, nullptr);
    const char* styles[] = {"", "clip:rect(auto 50px auto auto)",
        "clip:rect(60px,20px,10px,50px)", "clip:auto",
        "position:relative;clip:rect(0px,0px,0px,0px)",
        "position:fixed;clip:rect(-10px,60px,50px,-10px);clip-path:inset(20px)"};
    const float points[][2] = {{25,25}, {50,40}, {90,60}, {50,90}};
    const bool visible[][4] = {{false,true,false,false}, {true,true,false,true},
        {false,false,false,false}, {true,true,true,true}, {true,true,true,true},
        {false,true,false,false}};
    for (size_t phase = 0; phase < sizeof(styles) / sizeof(styles[0]); phase++) {
        SCOPED_TRACE(phase);
        if (phase) {
            ASSERT_TRUE(box->set_attribute("style", styles[phase]));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, true);
        }
        char output[96];
        snprintf(output, sizeof(output), "temp/ledger-next-clip-%zu.png", phase);
        render_html_doc(&ui, document->view_tree, output);
        ASSERT_FALSE(ui.render_failed);
        snprintf(output, sizeof(output), "temp/ledger-next-clip-%zu.svg", phase);
        char* svg = render_view_tree_to_svg(&ui, document->view_tree->root, 1200.0f, 800.0f);
        ASSERT_NE(svg, nullptr);
        EXPECT_TRUE(save_svg_to_file(svg, output));
        mem_free(svg);
        snprintf(output, sizeof(output), "temp/ledger-next-clip-%zu.png", phase);
        int width, height, channels;
        unsigned char* pixels = image_load(output, &width, &height, &channels, 4);
        ASSERT_NE(pixels, nullptr);
        for (size_t i = 0; i < 4; i++) {
            SCOPED_TRACE(i);
            const unsigned char* pixel = pixels +
                ((size_t)points[i][1] * (size_t)width + (size_t)points[i][0]) * 4;
            EXPECT_EQ(pixel[1], visible[phase][i] ? 0 : 255);
            // the clip rectangle covers both the owner's border box and lifted descendants.
            DomNode* hit = hit_at(points[i][0],points[i][1]);
            bool hit_box = hit == box || (hit && hit->parent == box);
            // clip-path hit testing is a separate existing conformance limit.
            if (phase != 5) EXPECT_EQ(hit_box, visible[phase][i]);
        }
        image_free(pixels);
    }
}

TEST_F(DynamicLayoutTest, LegacyClipResolvesLengthsInheritanceAndAutoEdgesAfterSizing) {
    load("<!doctype html><style>html,body{margin:0}#parent{font-size:10px;"
         "--edge:2em;clip:rect(calc(1em + 2px),auto,auto,var(--edge))}"
         "#child{position:absolute;width:100px;height:80px;clip:inherit}"
         "</style><div id='parent'><div id='child'></div></div>");
    ASSERT_NE(document, nullptr);
    DomElement* parent = element("parent");
    DomElement* child = element("child");
    ASSERT_NE(parent, nullptr);
    ASSERT_NE(child, nullptr);
    Bound clip;
    EXPECT_FALSE(render_clip_legacy_geometry(lam::view_require_block(parent), &clip));
    ASSERT_TRUE(render_clip_legacy_geometry(lam::view_require_block(child), &clip));
    EXPECT_FLOAT_EQ(clip.left, 20.0f);
    EXPECT_FLOAT_EQ(clip.top, 12.0f);
    EXPECT_FLOAT_EQ(clip.right, 100.0f);
    EXPECT_FLOAT_EQ(clip.bottom, 80.0f);
    ASSERT_TRUE(parent->set_attribute("style", "font-size:20px"));
    ASSERT_TRUE(child->set_attribute("style", "width:150px;height:90px"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    ASSERT_TRUE(render_clip_legacy_geometry(lam::view_require_block(child), &clip));
    EXPECT_FLOAT_EQ(clip.left, 40.0f);
    EXPECT_FLOAT_EQ(clip.top, 22.0f);
    EXPECT_FLOAT_EQ(clip.right, 150.0f);
    EXPECT_FLOAT_EQ(clip.bottom, 90.0f);
    ASSERT_TRUE(child->set_attribute("style", "clip:unset"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    EXPECT_FALSE(render_clip_legacy_geometry(lam::view_require_block(child), &clip));
}

TEST_F(DynamicLayoutTest, EarlyValueReadsPreserveFormDefaultsAndQueueValidation) {
    ASSERT_NO_FATAL_FAILURE(load_before_layout(
        "<!doctype html><input id='field' required placeholder='Example'>"
        "<textarea id='notes' readonly cols='12' placeholder='Notes'>draft</textarea>"));
    DomElement* field = element("field");
    DomElement* notes = element("notes");
    ASSERT_TRUE(field && notes);
    // a selector can request the current value before HTML style resolution.
    tc_ensure_init(field);
    tc_ensure_init(notes);
    DocState* state = (DocState*)document->state;
    ASSERT_NE(state, nullptr);
    layout_html_doc(&ui, document, false);
    ASSERT_TRUE(document->behavior_init_pending);
    ASSERT_NE(document->behavior_init_controls, nullptr);
    EXPECT_EQ(document->behavior_init_controls->length, 2);
    EXPECT_TRUE(form_control_is_required(state, field));
    EXPECT_TRUE(form_control_is_readonly(state, notes));
    EXPECT_TRUE(state_get_bool(state, field, STATE_PLACEHOLDER));
    EXPECT_FALSE(state_get_bool(state, notes, STATE_PLACEHOLDER));
    ASSERT_NE(notes->form_storage(), nullptr);
    EXPECT_EQ(notes->form_storage()->cols, 12);
    EXPECT_STREQ(notes->form_storage()->current_value, "draft");
    EXPECT_EQ(notes->form_storage()->selection_start, 5u);
}

TEST_F(DynamicLayoutTest, OptionalViewGroupsFollowRetainedStyleAndInputTypeChanges) {
    load("<!doctype html><style>"
         "input[type=text]::placeholder{color:red;opacity:.5;font-size:20px}"
         "input[type=file]::file-selector-button{color:blue;padding:2px}"
         "</style><div id='port' style='overflow:auto;width:100px;height:60px'>"
         "<div style='height:80px'></div><div id='target' "
         "style='height:60px;transform:translateX(5px)'></div></div>"
         "<input id='control' type='text' placeholder='Example'>");
    ASSERT_NE(document, nullptr);
    DomElement* port = element("port");
    DomElement* target = element("target");
    DomElement* control = element("control");
    ASSERT_NE(port, nullptr);
    ASSERT_NE(target, nullptr);
    ASSERT_NE(control, nullptr);
    ASSERT_NE(state_store_create(document), nullptr);
    ASSERT_NE(port->scroller, nullptr);
    ASSERT_NE(target->transform_prop(), nullptr);
    ASSERT_NE(control->form_storage(), nullptr);
    EXPECT_FALSE(port->scroll()->snap);
    EXPECT_FALSE(target->transformp()->individual);
    ASSERT_TRUE(control->form_storage()->placeholder_paint);
    EXPECT_TRUE(control->form_storage()->placeholder_paint->has_color);
    EXPECT_FLOAT_EQ(control->form_storage()->placeholder_paint->opacity, 0.5f);
    EXPECT_FALSE(control->form_storage()->file_button_paint);

    ASSERT_TRUE(port->set_attribute("style", "overflow:auto;width:100px;height:60px;scroll-padding-top:10%"));
    ASSERT_TRUE(target->set_attribute("style", "height:60px;scroll-margin-top:5px;translate:8px"));
    ASSERT_TRUE(control->set_attribute("type", "file"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);

    ASSERT_TRUE(port->scroll()->snap);
    EXPECT_EQ(port->scroll()->snap_style().snap_axis, SCROLL_SNAP_AXIS_NONE);
    EXPECT_FLOAT_EQ(port->scroll()->snap_style().scroll_padding[CSS_BOX_SIDE_TOP].percent, 0.1f);
    ASSERT_TRUE(target->scroll()->snap);
    EXPECT_FLOAT_EQ(target->scroll()->snap_style().scroll_margin[CSS_BOX_SIDE_TOP].pixels, 5.0f);
    radiant_queue_scroll_into_view(document, target, false, false, DOM_SCROLL_ALIGN_START,
        DOM_SCROLL_ALIGN_NEAREST, DOM_SCROLL_BEHAVIOR_AUTO);
    ASSERT_TRUE(layout_scroll_into_view_without_relayout(&ui, document));
    float scroll_y = 0.0f;
    scroll_state_get_position_for_view(document->state, static_cast<View*>(port), port->scroll()->pane,
        nullptr, &scroll_y, nullptr, nullptr);
    EXPECT_FLOAT_EQ(scroll_y, 69.0f);
    ASSERT_TRUE(target->transformp()->individual);
    EXPECT_FLOAT_EQ(target->transformp()->individual->values[0].params.translate.x, 8.0f);
    EXPECT_FALSE(control->form_storage()->placeholder_paint);
    ASSERT_TRUE(control->form_storage()->file_button_paint);
    EXPECT_FLOAT_EQ(control->form_storage()->file_button_paint->padding_left, 2.0f);

    ASSERT_TRUE(port->set_attribute("style", "overflow:auto;width:100px;height:60px"));
    ASSERT_TRUE(target->set_attribute("style", "height:60px;transform:translateX(5px)"));
    ASSERT_TRUE(control->set_attribute("type", "text"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);

    EXPECT_FALSE(port->scroll()->snap);
    EXPECT_FALSE(target->scroll()->snap);
    EXPECT_FALSE(target->transformp()->individual);
    EXPECT_TRUE(transform_has_functions(target->transform_prop()));
    EXPECT_TRUE(control->form_storage()->placeholder_paint);
    EXPECT_FALSE(control->form_storage()->file_button_paint);
}

TEST_F(DynamicLayoutTest, NamedViewTimelineTracksExitRangeInBothDirections) {
    load("<!doctype html><style>body{margin:0}main{height:200px;overflow:auto}"
        "section{height:200px;view-timeline-name:--panel;view-timeline-axis:block;--overlap:40px}"
        "@keyframes fade{to{opacity:0}}@keyframes drift{from{translate:0px}to{translate:40px}}"
        "#target{opacity:1;animation-name:fade,drift;animation-timing-function:linear;"
        "animation-fill-mode:both;animation-timeline:--panel,--panel;"
        "animation-range:contain 100% exit calc(100% - var(--overlap))}</style>"
        "<main id='port'><section><div id='target'>Visible</div></section><div style='height:300px'></div></main>");
    ASSERT_NE(document, nullptr);
    ASSERT_NE(state_store_create(document), nullptr);
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    DomElement* port = element("port");
    DomElement* target = element("target");
    ASSERT_TRUE(port->scroll()->pane);
    ASSERT_NE(document->state->animation_scheduler->first, nullptr);
    auto sample = [&](float y, float progress) {
        scroll_state_set_position_for_view(document->state, port, port->scroll()->pane, 0, y, false);
        layout_resolve_scrolled_sticky(document->view_tree);
        EXPECT_NEAR(target->inl()->opacity, 1.0f - progress, 0.001f);
        ASSERT_TRUE(target->transformp()->individual);
        EXPECT_NEAR(target->transformp()->individual->values[0].params.translate.x, 40.0f * progress, 0.001f);
    };
    sample(0, 0);
    sample(80, .5f);
    animation_scheduler_tick(document->state->animation_scheduler, 123.0, nullptr);
    sample(80, .5f);
    sample(180, 1);
    sample(40, .25f);
}

TEST_F(DynamicLayoutTest, ViewTimelineSamplesSizesBeforePaintWithoutAnIdleClock) {
    load("<!doctype html><style>main{height:200px;overflow:auto}section{height:200px;view-timeline:--panel}"
        "@keyframes grow{from{width:40px}to{width:140px}}"
        "#child{animation:grow linear both;animation-timeline:--panel}</style>"
        "<main id='port'><section><div id='child'>sample</div></section><div style='height:300px'></div></main>");
    ASSERT_NE(state_store_create(document), nullptr);
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    auto* port = element("port");
    ASSERT_TRUE(port->scroll()->pane);
    EXPECT_FLOAT_EQ(element("child")->width, 90);
    EXPECT_FALSE(document->state->animation_scheduler->has_active_animations);
    scroll_state_set_position_for_view(document->state, port, port->scroll()->pane, 0, 100, false);
    layout_resolve_scrolled_sticky(document->view_tree);
    layout_html_doc(&ui, document, true);
    EXPECT_FLOAT_EQ(element("child")->width, 115);
}

TEST_F(DynamicLayoutTest, HorizontalViewTimelineUsesInsetsAndRestoresUnfilledValues) {
    load("<!doctype html><style>main{width:200px;overflow:auto}section{width:200px;margin-left:200px;"
        "view-timeline:--subject x;view-timeline-inset:20px}article{width:600px}"
        "@keyframes fade{from{opacity:1}to{opacity:0}}#target{opacity:.8;animation:fade 1s linear;"
        "animation-timeline:--subject;animation-range:entry}</style>"
        "<main id='port'><article><section><div id='target'>Visible</div></section></article></main>");
    ASSERT_NE(document, nullptr);
    ASSERT_NE(state_store_create(document), nullptr);
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    DomElement* port = element("port");
    DomElement* target = element("target");
    ASSERT_TRUE(port->scroll()->pane);
    EXPECT_NEAR(target->inl()->opacity, .8f, .001f);
    scroll_state_set_position_for_view(document->state, port, port->scroll()->pane, 100, 0, false);
    layout_resolve_scrolled_sticky(document->view_tree);
    EXPECT_NEAR(target->inl()->opacity, .5f, .001f);
    scroll_state_set_position_for_view(document->state, port, port->scroll()->pane, 0, 0, false);
    layout_resolve_scrolled_sticky(document->view_tree);
    EXPECT_NEAR(target->inl()->opacity, .8f, .001f);
}

TEST_F(DynamicLayoutTest, AnimationAllocatesAndReleasesIndividualTransformGroup) {
    load("<!doctype html><style>@keyframes move{from{translate:0px}to{translate:40px}}</style>"
         "<div id='target' style='transform:scale(2)'></div>");
    ASSERT_NE(document, nullptr);
    DomElement* target = element("target");
    ASSERT_NE(target, nullptr);
    ASSERT_NE(state_store_create(document), nullptr);
    ASSERT_TRUE(target->set_attribute("style", "transform:scale(2);animation:move 1s linear -.5s both paused"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);

    ASSERT_TRUE(target->transformp()->individual);
    EXPECT_NE(target->transformp()->individual->samples[0], nullptr);
    EXPECT_FLOAT_EQ(target->transformp()->individual->values[0].params.translate.x, 20.0f);
    EXPECT_TRUE(target->transformp()->functions);

    ASSERT_TRUE(target->set_attribute("style", "transform:scale(2)"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);

    EXPECT_FALSE(target->transformp()->individual);
    EXPECT_TRUE(target->transformp()->functions);
}

TEST_F(DynamicLayoutTest, ColumnFlexMeasuresNestedWrappingRows) {
    load_nested_flex_toolbar("wrap", "wrap");
    ASSERT_NE(document, nullptr);
    check_flex_toolbar(102.0f);
    DomElement* inner = element("bar")->first_child->next_sibling->as_element();
    ASSERT_NE(inner, nullptr);
    ASSERT_TRUE(inner->set_attribute("style", "max-width:300px"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    check_flex_toolbar(96.0f);
}

TEST_F(DynamicLayoutTest, ColumnFlexMeasuresNowrapToolbarWithWrappingChild) {
    load_nested_flex_toolbar("nowrap", "wrap");
    ASSERT_NE(document, nullptr);
    check_flex_toolbar(96.0f);
}

TEST_F(DynamicLayoutTest, ColumnFlexMeasuresWrappingToolbarWithNowrapChild) {
    load_nested_flex_toolbar("wrap", "nowrap");
    ASSERT_NE(document, nullptr);
    check_flex_toolbar(74.0f);
}

TEST_F(DynamicLayoutTest, HtmlColorAttributesUseNamedCssColors) {
    load("<!doctype html><body id='body' bgcolor='navy'>"
         "<font id='font' color='ReD'>Text</font>"
         "<table><tr><td id='cell' bgcolor='lime'>Cell</td></tr></table>");
    ASSERT_NE(document, nullptr);
    for (const char* id : {"body", "cell"}) {
        DomElement* node = element(id);
        ASSERT_NE(node, nullptr);
        ASSERT_NE(node->bound, nullptr);
        ASSERT_NE(node->bound->background, nullptr);
        Color color = node->bound->background->color;
        EXPECT_EQ(color.r, 0);
        EXPECT_EQ(color.g, strcmp(id, "cell") == 0 ? 255 : 0);
        EXPECT_EQ(color.b, strcmp(id, "body") == 0 ? 128 : 0);
        EXPECT_EQ(color.a, 255);
    }
    DomElement* font = element("font");
    ASSERT_NE(font, nullptr);
    ASSERT_NE(font->in_line, nullptr);
    EXPECT_EQ(font->in_line->color.r, 255);
    EXPECT_EQ(font->in_line->color.g, 0);
    EXPECT_EQ(font->in_line->color.b, 0);
    EXPECT_TRUE(font->in_line->has_color);
}

TEST_F(DynamicLayoutTest, NormalFontFaceRegistersTheNormalWeight) {
    load("<!doctype html><style>@font-face{font-family:LedgerNormal;"
         "src:url('../test/layout/data/font/Ahem.ttf');font-weight:normal}"
         "</style><div>Text</div>");
    ASSERT_NE(document, nullptr);
    FontStyleDesc style = {};
    style.family = "LedgerNormal";
    style.size_px = 16.0f;
    style.weight = FONT_WEIGHT_NORMAL;
    style.slant = FONT_SLANT_NORMAL;
    const FontFaceDesc* face = font_face_find(ui.font_ctx, &style);
    ASSERT_NE(face, nullptr);
    EXPECT_EQ(face->weight, FONT_WEIGHT_NORMAL);
}

TEST_F(DynamicLayoutTest, RubyDefaultFallbackFollowsTheInheritedFamilyOnly) {
    load("<!doctype html><style>body{font-size:24px}rt{font-family:inherit}"
         "#named{font-family:Arial}#short{font:24px serif}</style>"
         "<ruby id=ua>a<rt id=reading>one</rt></ruby>"
         "<ruby id=named>b<rt id=child>two</rt></ruby>"
         "<ruby id=short>c<rt>three</rt></ruby>");
    auto check = [&]() {
        for (const char* id : {"ua", "reading", "named", "child", "short"}) {
            DomElement* node = element(id);
            ASSERT_TRUE(node && node->font) << id;
            const char* family = node->fontp()->platform_fallback_family;
            if (node == element("ua") || node == element("reading")) {
                EXPECT_STREQ(family, ui.default_font.family.get()) << id;
            } else {
                EXPECT_EQ(family, nullptr) << id;
            }
        }
    };
    check();
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    check();
}

TEST_F(DynamicLayoutTest, SlicedTextBoxTrimRestoresContinuationLeading) {
    load("<!doctype html><style>@font-face{font-family:Ahem;"
         "src:url('../test/layout/data/font/Ahem.ttf')}html,body{margin:0}"
         "#columns{columns:3;column-fill:auto;border:1px solid;width:800px;"
         "height:360px;font:40px/80px Ahem;orphans:1;widows:1}"
         "#trim{text-box-trim:trim-both;text-box-edge:text}"
         "</style><div id='columns'><div id='trim'>"
         "abc abc abc abc abc abc abc abc abc abc</div></div>");
    DomElement* trim = element("trim");
    ASSERT_NE(trim, nullptr);
    ViewText* text = lam::view_require<RDT_VIEW_TEXT>(trim->first_child);
    int index = 0;
    for (TextRect* rect = text->rect; rect; rect = rect->next, index++) {
        SCOPED_TRACE(index);
        float expected = index < 4 ? index * 80.0f :
            20.0f + ((index - 4) % 4) * 80.0f;
        EXPECT_FLOAT_EQ(rect->y, expected);
    }
    EXPECT_EQ(index, 10);
}

TEST_F(DynamicLayoutTest, NestedStartTrimUsesTheInnermostRequest) {
    load("<!doctype html><style>@font-face{font-family:Ahem;"
         "src:url('../test/layout/data/font/Ahem.ttf')}html,body{margin:0}"
         "#columns{columns:3;column-fill:auto;border:1px solid;width:800px;"
         "height:290px;font:40px/80px Ahem;orphans:1;widows:1;text-box-trim:trim-both}"
         "#trim{text-box-trim:trim-start;text-box-edge:text}"
         "</style><div id='columns'><div id='trim'>"
         "abc abc abc abc abc abc abc abc abc</div><div id='spacer' style='height:100px'></div></div>");
    DomElement* trim = element("trim");
    ASSERT_NE(trim, nullptr);
    ViewText* text = lam::view_require<RDT_VIEW_TEXT>(trim->first_child);
    ASSERT_NE(text->rect, nullptr);
    EXPECT_FLOAT_EQ(trim->y + text->rect->y, 1.0f);
    ASSERT_NE(element("spacer"), nullptr);
    EXPECT_FLOAT_EQ(element("spacer")->y, 161.0f);
}

TEST_F(DynamicLayoutTest, ClonedTextBoxTrimFitsFourLinesInEachFullColumn) {
    load("<!doctype html><style>@font-face{font-family:Ahem;"
         "src:url('../test/layout/data/font/Ahem.ttf')}html,body{margin:0}"
         ".columns{columns:3;column-fill:auto;border:1px solid;width:800px;"
         "height:290px;font:40px/80px Ahem;orphans:1;widows:1}"
         ".trim{text-box-trim:trim-both;text-box-edge:text;box-decoration-break:clone}"
         ".spacer{height:100px}</style><div class='columns'><div class='trim' id='trim'>"
         "abc abc abc abc abc abc abc abc abc abc</div>"
         "<div class='spacer' id='spacer'></div></div>"
         "<div class='columns'><div class='trim' id='short'>abc abc abc abc abc abc</div>"
         "<div class='spacer' id='short-spacer'></div></div>");
    DomElement* trim = element("trim");
    ASSERT_NE(trim, nullptr);
    ViewText* text = lam::view_require<RDT_VIEW_TEXT>(trim->first_child);
    int index = 0;
    for (TextRect* rect = text->rect; rect; rect = rect->next, index++) {
        SCOPED_TRACE(index);
        EXPECT_FLOAT_EQ(rect->x, (index / 4) * 280.0f);
        EXPECT_FLOAT_EQ(rect->y, (index % 4) * 80.0f);
    }
    EXPECT_EQ(index, 10);
    ASSERT_NE(element("spacer"), nullptr);
    EXPECT_FLOAT_EQ(element("spacer")->y, 121.0f);
    ASSERT_NE(element("short"), nullptr);
    ASSERT_NE(element("short-spacer"), nullptr);
    EXPECT_FLOAT_EQ(element("short")->width, 520.0f);
    EXPECT_FLOAT_EQ(element("short-spacer")->y, 121.0f);
}

static const char* mixed_column_lines =
    "<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
    "body{margin:0;font:16px/1 Ahem}div{width:320px;columns:3;column-gap:10px;height:32px}"
    "#columns,#sequential{column-fill:auto}#short{height:16px}#block{margin-left:7px}"
    "ruby{display:block ruby}rt{font:8px/1 Ahem}.plain ruby{display:block}.plain rt{display:none}"
    ".edge{margin:1px 3px 5px 7px;padding:3px 5px 7px 1px;border:solid;border-width:3px 1px 7px 5px}"
    "#edges{column-fill:auto}#edges.tall{height:64px}#wrapped ruby{display:ruby}"
    "#under{ruby-position:under}#adjoin{border-top:none}#noBorder{height:40px;column-fill:auto}"
    "#thick{border-bottom-width:18px}#deep{height:64px}"
    "</style><div id=columns>A<ruby id=block><span id=base>X</span><rt id=reading>Y</rt></ruby>B</div>"
    "<div id=sequential><ruby>X<rt>Y</rt></ruby>B</div>"
    "<div id=balanced><ruby>X<rt>Y</rt></ruby>B</div>"
    "<div id=short><ruby id=oversize>X<rt>Y</rt></ruby>B</div>"
    "<div id=edges>A<ruby class=edge id=sliced><span id=x>X</span><rt id=y>Y</rt></ruby>B</div>"
    "<div id=ordinary>A<p class=edge id=paragraph><span id=z>X</span></p>B</div>"
    "<div id=wrapped><p class=edge id=wrapper><ruby>X<rt>Y</rt></ruby></p>B</div>"
    "<div>A<ruby class=edge id=under>X<rt id=below>Y</rt></ruby>B</div>"
    "<div id=noBorder>A<ruby class=edge id=adjoin>X<rt id=above>Y</rt></ruby>B</div>"
    "<div id=deep>A<ruby class=edge id=thick>X<rt>Y</rt></ruby>B</div>"
    "<div><ruby id=padded style='padding-top:4px'>X<rt>Y</rt></ruby>B</div>"
    "<div><ruby id=margined style='margin-top:2px'>X<rt>Y</rt></ruby>B</div>"
    "<div><ruby id=closed style='margin-top:2px;padding-bottom:6px'>X<rt id=top>Y</rt></ruby>B</div>"
    "<div style='columns:2;height:50px'><ruby id=pair style='border-top:8px solid;padding-bottom:6px'>"
    "X<rt>Y</rt></ruby>B</div><div style='columns:2;height:50px'>A"
    "<ruby id=tail style='border-top:8px solid;padding-bottom:6px'>X<rt>Y</rt></ruby>B</div>";

TEST_F(DynamicLayoutTest, MulticolMixedLinesStayInSourceOrderAroundOneBlockRuby) {
    load(mixed_column_lines);
    DomElement* columns = element("columns");
    ASSERT_NE(columns, nullptr);
    for (bool plain : {false, true, false}) {
        ASSERT_TRUE(columns->set_attribute("class", plain ? "plain" : "annotated"));
        radiant_recascade_document(document);
        for (bool retained : {false, true}) {
            layout_html_doc(&ui, document, retained);
            TextRect* before = lam::view_require<RDT_VIEW_TEXT>(columns->first_child)->rect;
            TextRect* after = lam::view_require<RDT_VIEW_TEXT>(columns->last_child)->rect;
            ASSERT_NE(before, nullptr);
            ASSERT_NE(after, nullptr);
            EXPECT_FLOAT_EQ(before->x, 0.0f);
            EXPECT_FLOAT_EQ(before->y, 0.0f);
            // the 16px block fits below A. The 24px annotated line needs a new column.
            DomElement* block = element("block");
            EXPECT_FLOAT_EQ(block->x + element("base")->x, plain ? 7.0f : 117.0f);
            EXPECT_FLOAT_EQ(block->y + element("base")->y, plain ? 16.0f : 8.0f);
            if (!plain) {
                EXPECT_FLOAT_EQ(block->x + element("reading")->x, 117.0f);
                EXPECT_FLOAT_EQ(block->y + element("reading")->y, 0.0f);
                // the reading's leading leaves a break before the line. The
                // block still paints the remaining space under the prefix.
                ASSERT_EQ(block->layout_fragments_count(), 2);
                LayoutFragmentBox* opening = block->layout_fragment_list();
                ASSERT_NE(opening, nullptr);
                EXPECT_FLOAT_EQ(opening->y, 16.0f);
                EXPECT_FLOAT_EQ(opening->height, 16.0f);
                ASSERT_NE(opening->next, nullptr);
                EXPECT_FLOAT_EQ(opening->next->x, 110.0f);
                EXPECT_FLOAT_EQ(opening->next->height, 24.0f);
            } else {
                EXPECT_LE(block->layout_fragments_count(), 1);
            }
            EXPECT_FLOAT_EQ(after->x, plain ? 110.0f : 220.0f);
            EXPECT_FLOAT_EQ(after->y, 0.0f);
        }
    }
}

TEST_F(DynamicLayoutTest, MulticolTrailingLineStartsAfterTheOccupiedRubyColumn) {
    load(mixed_column_lines);
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_LE(element("oversize")->layout_fragments_count(), 1);
        EXPECT_FLOAT_EQ(element("oversize")->height, 24.0f);
        for (const char* id : {"sequential", "balanced", "short"}) {
            SCOPED_TRACE(id);
            DomElement* columns = element(id);
            TextRect* after = lam::view_require<RDT_VIEW_TEXT>(columns->last_child)->rect;
            ASSERT_NE(after, nullptr);
            EXPECT_FLOAT_EQ(after->x, 110.0f);
            EXPECT_FLOAT_EQ(after->y, 0.0f);
        }
    }
}

TEST_F(DynamicLayoutTest, MulticolBalancesReadingSpaceSeparatelyFromStartMargin) {
    load(mixed_column_lines);
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        for (const char* id : {"padded", "margined"}) {
            DomElement* block = element(id);
            ASSERT_NE(block, nullptr);
            ASSERT_EQ(block->layout_fragments_count(), 2);
            LayoutFragmentBox* first = block->layout_fragment_list();
            ASSERT_NE(first, nullptr);
            ASSERT_NE(first->next, nullptr);
            // the full 24px stack travels to the next column. Only padding
            // can reduce the unbreakable line size used during balancing.
            EXPECT_FLOAT_EQ(first->height, block == element("padded") ? 20.0f : 22.0f);
            EXPECT_FLOAT_EQ(first->next->height, 24.0f);
            EXPECT_FLOAT_EQ(first->next->x, 110.0f);
        }
        DomElement* closed = element("closed");
        EXPECT_LE(closed->layout_fragments_count(), 1);
        EXPECT_FLOAT_EQ(closed->height, 30.0f);
        EXPECT_FLOAT_EQ(closed->y + element("top")->y, 2.0f);
        // two columns must also hold B. Without A the line fits with the
        // opening edge. With A the continuing line shares its column with B.
        EXPECT_LE(element("pair")->layout_fragments_count(), 1);
        EXPECT_FLOAT_EQ(element("pair")->height, 38.0f);
        DomElement* tail = element("tail");
        ASSERT_EQ(tail->layout_fragments_count(), 2);
        EXPECT_FLOAT_EQ(tail->layout_fragment_list()->height, 30.0f);
        EXPECT_FLOAT_EQ(tail->layout_fragment_list()->next->height, 30.0f);
    }
}

TEST_F(DynamicLayoutTest, MulticolSlicesOpeningAndClosingEdgesAroundOneLine) {
    load(mixed_column_lines);
    DomElement* columns = element("edges");
    DomElement* block = element("sliced");
    ASSERT_NE(columns, nullptr);
    ASSERT_NE(block, nullptr);
    for (bool tall : {false, true, false}) {
        ASSERT_TRUE(columns->set_attribute("class", tall ? "tall" : ""));
        radiant_recascade_document(document);
        for (bool retained : {false, true}) {
            layout_html_doc(&ui, document, retained);
            TextRect* after = lam::view_require<RDT_VIEW_TEXT>(columns->last_child)->rect;
            ASSERT_NE(after, nullptr);
            EXPECT_FLOAT_EQ(block->x, 7.0f);
            EXPECT_FLOAT_EQ(block->y, tall ? 17.0f : 0.0f);
            EXPECT_FLOAT_EQ(block->width, tall ? 90.0f : 310.0f);
            EXPECT_FLOAT_EQ(block->height, tall ? 41.0f : 32.0f);
            EXPECT_FLOAT_EQ(block->x + element("x")->x, tall ? 13.0f : 123.0f);
            EXPECT_FLOAT_EQ(block->y + element("x")->y, tall ? 28.0f : 8.0f);
            EXPECT_FLOAT_EQ(block->y + element("y")->y, tall ? 20.0f : 0.0f);
            EXPECT_FLOAT_EQ(after->x, tall ? 110.0f : 330.0f);
            EXPECT_FLOAT_EQ(after->y, 0.0f);
            if (tall) {
                EXPECT_LE(block->layout_fragments_count(), 1);
                continue;
            }
            ASSERT_EQ(block->layout_fragments_count(), 3);
            LayoutFragmentBox* piece = block->layout_fragment_list();
            for (float height : {15.0f, 24.0f, 14.0f}) {
                ASSERT_NE(piece, nullptr);
                EXPECT_FLOAT_EQ(piece->width, 90.0f);
                EXPECT_FLOAT_EQ(piece->height, height);
                piece = piece->next;
            }
        }
    }
}

TEST_F(DynamicLayoutTest, MulticolSliceTruncatesStartMarginAndKeepsClosingDecorationWhole) {
    load(mixed_column_lines);
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        DomElement* paragraph = element("paragraph");
        ASSERT_NE(paragraph, nullptr);
        EXPECT_FLOAT_EQ(paragraph->x, 117.0f);
        EXPECT_FLOAT_EQ(paragraph->y + element("z")->y, 6.0f);
        for (const char* id : {"ordinary", "wrapped"}) {
            SCOPED_TRACE(id);
            DomElement* columns = element(id);
            TextRect* after = lam::view_require<RDT_VIEW_TEXT>(columns->last_child)->rect;
            ASSERT_NE(after, nullptr);
            bool ordinary = columns == element("ordinary");
            DomElement* block = ordinary ? paragraph : element("wrapper");
            ASSERT_EQ(block->layout_fragments_count(), 2);
            LayoutFragmentBox* first = block->layout_fragment_list();
            ASSERT_NE(first, nullptr);
            ASSERT_NE(first->next, nullptr);
            EXPECT_FLOAT_EQ(first->y, ordinary ? 0.0f : 1.0f);
            EXPECT_FLOAT_EQ(first->height, ordinary ? 22.0f : 27.0f);
            EXPECT_FLOAT_EQ(first->next->height, 14.0f);
            EXPECT_FLOAT_EQ(after->x, ordinary ? 330.0f : 220.0f);
            EXPECT_FLOAT_EQ(after->y, 0.0f);
        }
    }
}

TEST_F(DynamicLayoutTest, MulticolReadingsBorrowOnlyTheEdgesThatRemain) {
    load(mixed_column_lines);
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        DomElement* under = element("under");
        ASSERT_NE(under, nullptr);
        // the final 7px of the reading fit inside the end padding.
        ASSERT_EQ(under->layout_fragments_count(), 2);
        EXPECT_FLOAT_EQ(under->layout_fragment_list()->height, 23.0f);
        EXPECT_FLOAT_EQ(under->layout_fragment_list()->next->height, 14.0f);
        EXPECT_FLOAT_EQ(under->y + element("below")->y, 22.0f);
        DomElement* adjoin = element("adjoin");
        ASSERT_NE(adjoin, nullptr);
        // truncating the start margin restores the 1px it held on the first line.
        EXPECT_FLOAT_EQ(adjoin->height, 38.0f);
        EXPECT_FLOAT_EQ(adjoin->y + element("above")->y, 0.0f);
        EXPECT_FLOAT_EQ(element("thick")->height, 52.0f);
        EXPECT_FLOAT_EQ(element("thick")->width, 90.0f);
    }
}

TEST_F(DynamicLayoutTest, MulticolStartTrimAppliesToContinuationColumns) {
    load("<!doctype html><style>@font-face{font-family:Ahem;"
         "src:url('../test/layout/data/font/Ahem.ttf')}html,body{margin:0}"
         "#columns{columns:3;column-fill:auto;border:1px solid;width:800px;"
         "height:240px;font:40px/80px Ahem;orphans:1;widows:1;text-box-trim:trim-both}"
         "#trim{text-box-trim:trim-end;text-box-edge:text}.spacer{height:5px}"
         "</style><div id='columns'><div class='spacer'></div><div id='trim'>"
         "abc abc abc abc abc abc abc</div><div class='spacer'></div></div>");
    DomElement* trim = element("trim");
    ASSERT_NE(trim, nullptr);
    ViewText* text = lam::view_require<RDT_VIEW_TEXT>(trim->first_child);
    int index = 0;
    for (TextRect* rect = text->rect; rect; rect = rect->next, index++) {
        SCOPED_TRACE(index);
        float expected = index < 2 ? 26.0f + index * 80.0f :
            1.0f + ((index - 2) % 3) * 80.0f;
        EXPECT_FLOAT_EQ(trim->y + rect->y, expected);
    }
    EXPECT_EQ(index, 7);
}

TEST_F(DynamicLayoutTest, RubyLineBreakingKeepsPunctuationSpacingForUnbreakableRuns) {
    load("<!doctype html><html lang='ja'><meta charset='utf-8'><style>"
         "div{font:16px/3 serif;width:1em}span{white-space:nowrap}</style>"
         "<div><span id='first'>「</span>あ<span>」</span><span id='wrap'>「</span><span id='next'>い</span></div>"
         "<div>」<br><span id='hard'>「</span>い</div>"
         "<div>あ<span id='single'>「</span>い</div>"
         "<div>」<span id='soft' style='white-space:normal'>「</span>い</div>"
         "<div style='text-spacing-trim:space-all'>」<span id='all'>「</span>い</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("first")->width, 16);
        EXPECT_FLOAT_EQ(element("wrap")->width, 8);
        EXPECT_FLOAT_EQ(element("next")->x - element("wrap")->x, 8);
        EXPECT_FLOAT_EQ(element("hard")->width, 16);
        EXPECT_FLOAT_EQ(element("single")->width, 16);
        EXPECT_FLOAT_EQ(element("soft")->width, 16);
        EXPECT_FLOAT_EQ(element("all")->width, 16);
    }
}

TEST_F(DynamicLayoutTest, PairedPunctuationUsesTheSameAdvanceAcrossInlineBoundaries) {
    load("<!doctype html><html lang='ja'><meta charset='utf-8'><style>"
         "div{font:20px/3 serif;width:4em}.narrow{width:3em}</style>"
         "<div id='whole'>あ」「い</div><div>あ」<span id='opening'>「</span><span id='last'>い</span></div>"
         "<div id='wrap' class='narrow'>あ」「い</div>"
         "<div id='twice' style='white-space:nowrap'>あ」「い」「う</div>"
         "<div class='narrow'>あ」<span id='moved'>「</span><span id='following'>い</span></div>"
         "<div id='all' style='text-spacing-trim:space-all'>あ」「い</div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("whole")->first_child->width, 70);
        EXPECT_FLOAT_EQ(element("opening")->width, 10);
        EXPECT_FLOAT_EQ(element("last")->x - element("opening")->x, 10);
        EXPECT_FLOAT_EQ(element("moved")->width, 20);
        EXPECT_FLOAT_EQ(element("following")->x - element("moved")->x, 20);
        EXPECT_FLOAT_EQ(element("wrap")->height, 120);
        EXPECT_FLOAT_EQ(element("wrap")->first_child->width, 40);
        EXPECT_FLOAT_EQ(element("twice")->first_child->width, 120);
        EXPECT_FLOAT_EQ(element("all")->first_child->width, 80);
    }
}

TEST_F(DynamicLayoutTest, PairedPunctuationDoesNotRepeatThePrimaryFontSpacingAdjustment) {
    load("<!doctype html><meta charset='utf-8'><style>@font-face{font-family:PairTest;"
         "src:url('../test/layout/data/support/fonts/noto/cjk/NotoSansCJKjp-Regular-subset-halt.otf')}"
         "div{font:20px PairTest}</style>"
         "<div id='whole'>国）（国</div><div><span id='left'>国）</span><span id='right'>（国</span></div>");
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        TextRect* text = lam::view_require_text(element("whole")->first_child)->rect;
        ASSERT_NE(text, nullptr);
        EXPECT_EQ(text->length, strlen("国）（国"));
        EXPECT_FLOAT_EQ(text->width, 70);
        EXPECT_FLOAT_EQ(element("left")->width + element("right")->width, text->width);
    }
}

TEST_F(DynamicLayoutTest, ClosingPunctuationCanFitByTrimmingItsLineEnd) {
    load("<!doctype html><style>@font-face{font-family:TrimTest;"
         "src:url('../test/layout/data/support/fonts/noto/cjk/NotoSansCJKjp-Regular-subset-halt.otf')}"
         "#trim{font:20px TrimTest;width:72px;text-spacing-trim:trim-start}"
         "</style><div id='trim'>国国国）国国国）</div>");
    DomElement* trim = element("trim");
    ASSERT_NE(trim, nullptr);
    ViewText* text = lam::view_require<RDT_VIEW_TEXT>(trim->first_child);
    ASSERT_NE(text->rect, nullptr);
    EXPECT_EQ(text->rect->length, strlen("国国国）"));
    ASSERT_NE(text->rect->next, nullptr);
    EXPECT_EQ(text->rect->next->length, strlen("国国国）"));
    EXPECT_EQ(text->rect->next->next, nullptr);
    EXPECT_FLOAT_EQ(text->rect->width, 70.0f);
}

TEST_F(DynamicLayoutTest, CjkHyphenBreakingRespectsExplicitScriptSubtags) {
    load("<!doctype html><div id='ja' lang='ja'></div><div id='jp' lang='JA-jp'></div>"
         "<div id='hang' lang='ja-Hang'></div><div id='latin' lang='zh-Latn'></div>"
         "<div id='zh' lang='zh-Hant'></div><div id='ko' lang='ko'></div>"
         "<div id='hani' lang='ko-Hani'></div><div id='extension' lang='ja-x-Hang'></div>"
         "<div id='hanb' lang='zh-Hanb'></div><div id='bopo' lang='zh-Bopo'></div>"
         "<div id='hira' lang='ja-Hira'></div><div id='kana' lang='en-Kana'></div>");
    for (const char* id : {"ja", "jp", "hang", "latin", "zh", "ko", "hani", "extension",
                            "hanb", "bopo", "hira", "kana"}) {
        SCOPED_TRACE(id);
        DomElement* owner = element(id);
        ASSERT_NE(owner, nullptr);
        bool allows = strcmp(id, "hang") != 0 && strcmp(id, "latin") != 0 && strcmp(id, "ko") != 0;
        for (uint32_t punctuation : {0x301Cu, 0x30A0u}) {
            for (CssEnum mode : {CSS_VALUE_NORMAL, CSS_VALUE_LOOSE, CSS_VALUE_STRICT}) {
                EXPECT_EQ(layout_text_allows_letter_break(0x4EAC, punctuation, mode,
                    false, false, owner), allows && mode != CSS_VALUE_STRICT);
            }
        }
    }
}

TEST_F(DynamicLayoutTest, JapaneseWaveDashBreaksInFlowAndAcrossInlineSeams) {
    load("<!doctype html><style>@font-face{font-family:CjkBreak;"
         "src:url('../test/layout/data/font/NotoSansSC-Subset.otf')}"
         "div{font:20px/20px CjkBreak;width:40px;line-break:loose}"
         "</style><div id='plain' lang='ja'>東京〜大阪</div>"
         "<div id='seam' lang='ja'><span>東京</span><span>〜大阪</span></div>"
         "<div id='minimum' lang='ja' style='width:min-content'>東京〜大阪</div>");
    DomElement* plain = element("plain");
    DomElement* seam = element("seam");
    DomElement* minimum = element("minimum");
    ASSERT_NE(plain, nullptr);
    ASSERT_NE(seam, nullptr);
    ASSERT_NE(minimum, nullptr);
    ViewText* text = lam::view_require<RDT_VIEW_TEXT>(plain->first_child);
    ASSERT_NE(text->rect, nullptr);
    EXPECT_EQ(text->rect->length, strlen("東京"));
    ASSERT_NE(text->rect->next, nullptr);
    EXPECT_EQ(text->rect->next->length, strlen("〜大"));
    EXPECT_FLOAT_EQ(plain->height, 60.0f);
    EXPECT_FLOAT_EQ(seam->height, plain->height);
    EXPECT_FLOAT_EQ(minimum->width, 20.0f);
}

TEST_F(DynamicLayoutTest, FloatPrescanStopsAtAnEmptyListItem) {
    load("<!doctype html><style>#host{width:200px}"
         "#item{display:list-item;height:60px}#float{float:right;width:20px;height:20px}"
         "</style><div id='host'><div id='item'></div><div id='float'></div></div>");
    DomElement* item = element("item");
    DomElement* floated = element("float");
    ASSERT_NE(item, nullptr);
    ASSERT_NE(floated, nullptr);
    EXPECT_FLOAT_EQ(floated->y, item->y + item->height);
}

TEST_F(DynamicLayoutTest, OrthogonalFallbackUsesScrollportAcrossContainment) {
    StrBuf* source = strbuf_create("<!doctype html><style>html{font:15px/1 sans-serif;writing-mode:vertical-lr}"
         "article{writing-mode:horizontal-tb;height:50vh;overflow:hidden}"
         "aside{writing-mode:vertical-rl;width:2em;margin:4em 0;padding:2em 0;"
         "border:4px solid;overflow:hidden}div{width:calc(2em + 8px)}"
         ".middle{contain:layout size}.scroll{contain:layout size}.large{height:120vh}"
         "</style>");
    const char* ids[] = {"middle", "scroll", "large"};
    for (const char* id : ids) {
        strbuf_append_format(source, "<article class='%s'><div class='%s'><aside id='%s'>",
            id, strcmp(id, "scroll") == 0 ? "" : "middle", id);
        for (int repeat = 0; repeat < 8; repeat++)
            strbuf_append_str(source, "abcde fghijk lmnop qrstu vwxyz ");
        strbuf_append_str(source, "</aside></div></article>");
    }
    load(source->str);
    strbuf_free(source);
    for (const char* id : {"middle", "scroll", "large"}) {
        SCOPED_TRACE(id);
        DomElement* aside = element(id);
        ASSERT_NE(aside, nullptr);
        // containment does not remove the nearest scrollport's fixed inline constraint.
        EXPECT_FLOAT_EQ(aside->height, strcmp(id, "large") == 0 ? 680.0f : 280.0f);
    }
}

TEST_F(DynamicLayoutTest, GridLastBaselineUsesTheLastLine) {
    load("<!doctype html><style>html,body{margin:0}"
         ".grid{display:grid;grid-template-columns:100px 100px;font:20px/20px serif}"
         "#first{align-items:first baseline}#last{align-items:last baseline}"
         "</style><div class='grid' id='first'>"
         "<div id='firstTall'>One<br>Two<br>Three</div><div id='firstShort'>One</div></div>"
         "<div class='grid' id='last'>"
         "<div id='lastTall'>One<br>Two<br>Three</div><div id='lastShort'>One</div></div>");
    ASSERT_NE(document, nullptr);
    for (const char* prefix : {"first", "last"}) {
        char tall_id[24], short_id[24];
        snprintf(tall_id, sizeof(tall_id), "%sTall", prefix);
        snprintf(short_id, sizeof(short_id), "%sShort", prefix);
        DomElement* tall = element(tall_id);
        DomElement* short_item = element(short_id);
        ASSERT_NE(tall, nullptr);
        ASSERT_NE(short_item, nullptr);
        EXPECT_FLOAT_EQ(tall->height, 60.0f);
        EXPECT_FLOAT_EQ(short_item->height, 20.0f);
        EXPECT_FLOAT_EQ(short_item->y - tall->y,
            strcmp(prefix, "last") == 0 ? 40.0f : 0.0f);
    }
    ASSERT_TRUE(element("last")->set_attribute("style", "align-items:first baseline"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    EXPECT_FLOAT_EQ(element("lastShort")->y, element("lastTall")->y);
    EXPECT_FLOAT_EQ(element("lastShort")->height, 20.0f);
}

TEST_F(DynamicLayoutTest, GridKeepsFirstAndLastBaselineGroupsSeparate) {
    load("<!doctype html><style>html,body{margin:0}"
         "#grid{display:grid;grid-template-columns:100px 100px 100px 100px;"
         "grid-template-rows:100px;font:20px/20px serif}"
         ".first{align-self:first baseline}.last{align-self:last baseline}"
         "</style><div id='grid'>"
         "<div id='firstTall' class='first'>One<br>Two<br>Three</div>"
         "<div id='firstShort' class='first'>One</div>"
         "<div id='lastTall' class='last'>One<br>Two</div>"
         "<div id='lastShort' class='last'>One</div></div>");
    ASSERT_NE(document, nullptr);
    const struct { const char* id; float y; float height; } expected[] = {
        {"firstTall", 0.0f, 60.0f}, {"firstShort", 0.0f, 20.0f},
        {"lastTall", 60.0f, 40.0f}, {"lastShort", 80.0f, 20.0f},
    };
    for (const auto& entry : expected) {
        SCOPED_TRACE(entry.id);
        DomElement* child = element(entry.id);
        ASSERT_NE(child, nullptr);
        EXPECT_FLOAT_EQ(child->y, entry.y);
        EXPECT_FLOAT_EQ(child->height, entry.height);
    }
}

TEST_F(DynamicLayoutTest, FlexFirstAndLastBaselinesUseSeparateLineMetrics) {
    load("<!doctype html><style>html,body{margin:0}"
         ".row{display:flex;width:200px;font:20px/20px serif}.row>div{width:100px;flex:none}"
         "#first{align-items:first baseline}#last{align-items:last baseline}"
         "#fixed{align-items:last baseline;height:100px}"
         "</style><div class='row' id='first'>"
         "<div id='firstTall'>One<br>Two<br>Three</div><div id='firstShort'>One</div></div>"
         "<div class='row' id='last'>"
         "<div id='lastTall'>One<br>Two<br>Three</div><div id='lastShort'>One</div></div>"
         "<div class='row' id='fixed'>"
         "<div id='fixedTall'>One<br>Two<br>Three</div><div id='fixedShort'>One</div></div>");
    ASSERT_NE(document, nullptr);
    for (const char* prefix : {"first", "last", "fixed"}) {
        SCOPED_TRACE(prefix);
        char tall_id[24], short_id[24];
        snprintf(tall_id, sizeof(tall_id), "%sTall", prefix);
        snprintf(short_id, sizeof(short_id), "%sShort", prefix);
        DomElement* tall = element(tall_id);
        DomElement* short_item = element(short_id);
        ASSERT_NE(tall, nullptr);
        ASSERT_NE(short_item, nullptr);
        EXPECT_FLOAT_EQ(tall->height, 60.0f);
        EXPECT_FLOAT_EQ(short_item->height, 20.0f);
        EXPECT_FLOAT_EQ(tall->y, strcmp(prefix, "fixed") == 0 ? 40.0f : 0.0f);
        EXPECT_FLOAT_EQ(short_item->y - tall->y,
            strcmp(prefix, "first") == 0 ? 0.0f : 40.0f);
    }
    ASSERT_TRUE(element("last")->set_attribute("style", "align-items:first baseline"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    EXPECT_FLOAT_EQ(element("lastShort")->y, element("lastTall")->y);
}

TEST_F(DynamicLayoutTest, FlexKeepsFirstAndLastBaselineGroupsSeparate) {
    load("<!doctype html><style>html,body{margin:0}"
         "#row{display:flex;flex-direction:row-reverse;width:400px;height:100px;font:20px/20px serif}"
         "#row>div{width:100px;flex:none}.first{align-self:first baseline}.last{align-self:last baseline}"
         "</style><div id='row'><div id='firstTall' class='first'>One<br>Two<br>Three</div>"
         "<div id='firstShort' class='first'>One</div><div id='lastTall' class='last'>One<br>Two</div>"
         "<div id='lastShort' class='last'>One</div></div>");
    ASSERT_NE(document, nullptr);
    const struct { const char* id; float y; float height; } expected[] = {
        {"firstTall", 0.0f, 60.0f}, {"firstShort", 0.0f, 20.0f},
        {"lastTall", 60.0f, 40.0f}, {"lastShort", 80.0f, 20.0f},
    };
    for (const auto& entry : expected) {
        SCOPED_TRACE(entry.id);
        DomElement* child = element(entry.id);
        ASSERT_NE(child, nullptr);
        EXPECT_FLOAT_EQ(child->y, entry.y);
        EXPECT_FLOAT_EQ(child->height, entry.height);
    }
}

TEST_F(DynamicLayoutTest, FlexLastBaselineRespectsWrappedLinesAndAutoMargins) {
    load("<!doctype html><style>html,body{margin:0}.row{display:flex;font:20px/20px serif;"
         "align-items:last baseline;height:200px;width:200px;flex-wrap:wrap;align-content:stretch}"
         ".row>div{width:100px;flex:none}#auto{height:100px;width:300px;flex-wrap:nowrap}"
         "</style><div class='row'><div id='a'>One<br>Two<br>Three</div><div id='b'>One</div>"
         "<div id='c'>One<br>Two</div><div id='d'>One</div></div>"
         "<div class='row' id='auto'><div id='tall'>One<br>Two<br>Three</div>"
         "<div id='margin' style='margin-top:auto'>One</div>"
         "<div id='start' style='align-self:start'>One</div></div>");
    ASSERT_NE(document, nullptr);
    const struct { const char* id; float y; } expected[] = {
        {"a", 50.0f}, {"b", 90.0f}, {"c", 160.0f}, {"d", 180.0f},
        {"tall", 40.0f}, {"margin", 80.0f}, {"start", 0.0f},
    };
    for (const auto& entry : expected) {
        SCOPED_TRACE(entry.id);
        ASSERT_NE(element(entry.id), nullptr);
        EXPECT_FLOAT_EQ(element(entry.id)->y, entry.y);
    }
}

TEST_F(DynamicLayoutTest, NestedColumnWithoutBaselineGroupUsesItsFirstChild) {
    load("<!doctype html><style>html,body{margin:0}div{display:flex}"
         "#row{width:100px;height:100px;align-items:baseline}"
         ".column{flex-direction:column}</style><div id='row'>"
         "<div style='width:50px;height:60px'></div><div id='column' class='column'>"
         "<div style='width:50px;height:80px' class='column'>"
         "<div style='width:50px;height:30px' class='column'></div>"
         "<div style='width:50px;height:40px' class='column'></div></div></div></div>");
    ASSERT_NE(document, nullptr);
    ASSERT_NE(element("column"), nullptr);
    EXPECT_FLOAT_EQ(element("column")->y, 30.0f);
    EXPECT_FLOAT_EQ(element("column")->height, 80.0f);
}

TEST_F(DynamicLayoutTest, WhitespaceCacheTracksOverridesAndRetainedStyleChanges) {
    load("<!doctype html><style>html,body{margin:0}#host,#ua{font:10px/10px monospace}</style>"
         "<div id='host' style='white-space:pre'>A  B\nC<span id='override' style='white-space:normal'> D  E</span></div>"
         "<pre id='ua'>A  B\nC</pre>");
    ASSERT_NE(document, nullptr);
    LayoutContext context = {};
    context.doc = lam::up(document);
    DomNode* inherited = element("host")->first_child;
    DomNode* overridden = element("override")->first_child;
    DomNode* ua = element("ua")->first_child;
    ASSERT_NE(inherited, nullptr);
    ASSERT_NE(overridden, nullptr);
    ASSERT_NE(ua, nullptr);
    for (int query = 0; query < 3; query++)
        EXPECT_EQ(get_white_space_value(inherited, &context), CSS_VALUE_PRE);
    EXPECT_EQ(get_white_space_value(overridden, &context), CSS_VALUE_NORMAL);
    EXPECT_EQ(get_white_space_value(ua, &context), CSS_VALUE_PRE);
    EXPECT_FLOAT_EQ(element("host")->height, 20.0f);
    EXPECT_FLOAT_EQ(element("ua")->height, 20.0f);
    EXPECT_EQ(get_white_space_value(inherited, &context), CSS_VALUE_PRE);
    ASSERT_TRUE(element("host")->set_attribute("style", "white-space:normal"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    EXPECT_EQ(get_white_space_value(inherited, &context), CSS_VALUE_NORMAL);
    EXPECT_EQ(get_white_space_value(overridden, &context), CSS_VALUE_NORMAL);
    EXPECT_EQ(get_white_space_value(ua, &context), CSS_VALUE_PRE);
    EXPECT_FLOAT_EQ(element("host")->height, 10.0f);
    EXPECT_FLOAT_EQ(element("ua")->height, 20.0f);
}

TEST_F(DynamicLayoutTest, VideoCyclicPercentageHeightRetainsNaturalAndFallbackSize) {
    ASSERT_EQ(write_text_file_atomic("temp/ledger-cyclic-video.svg",
        "<svg xmlns='http://www.w3.org/2000/svg' width='200' height='100'>"
        "<rect width='200' height='100' fill='red'/></svg>"), 0);
    for (bool has_poster : {true, false}) {
        SCOPED_TRACE(has_poster);
        if (document) { ui.document = nullptr; free_document(document); document = nullptr; }
        StrBuf* source = strbuf_create("<!doctype html><style>body{margin:0}"
            "#frame{width:320px}video{display:block;width:100%;height:100%}</style>"
            "<div id='frame'><video id='media'");
        if (has_poster) strbuf_append_str(source, " poster='ledger-cyclic-video.svg'");
        strbuf_append_str(source, "></video></div>");
        load(source->str);
        strbuf_free(source);
        ViewBlock* media = lam::view_require_block(static_cast<View*>(element("media")));
        ReplacedIntrinsicFacts facts = layout_replaced_intrinsic_facts(nullptr, media);
        EXPECT_EQ(facts.has_natural_aspect_ratio, has_poster);
        if (has_poster) EXPECT_FLOAT_EQ(facts.natural_aspect_ratio, 2.0f);
        float automatic_height = has_poster ? 160.0f : 150.0f;
        struct Case { const char* parent_style; const char* media_style; float height; };
        const Case cases[] = {
            {"width:320px", "", automatic_height},
            {"width:320px;height:240px", "", 240.0f},
            {"width:320px;height:0px", "", 0.0f},
            {"width:320px", "height:50%", automatic_height},
            {"width:320px;height:200px", "height:50%", 100.0f},
            {"width:320px", "", automatic_height}
        };
        for (const Case& entry : cases) {
            SCOPED_TRACE(entry.parent_style);
            SCOPED_TRACE(entry.media_style);
            ASSERT_TRUE(element("frame")->set_attribute("style", entry.parent_style));
            ASSERT_TRUE(element("media")->set_attribute("style", entry.media_style));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, false);
            EXPECT_NEAR(media->width, 320.0f, 0.01f);
            EXPECT_NEAR(media->height, entry.height, 0.01f);
        }
        if (has_poster) {
            ASSERT_TRUE(element("media")->set_attribute("style",
                "box-sizing:border-box;padding:10px;border:2px solid black"));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, false);
            EXPECT_NEAR(media->width, 320.0f, 0.01f);
            EXPECT_NEAR(media->height, 172.0f, 0.01f);
        }
    }
}

TEST_F(DynamicLayoutTest, VideoPosterPaintsWithoutSourceAndSurvivesReplacement) {
    ASSERT_EQ(write_text_file_atomic("temp/ledger-impl-poster.svg",
        "<svg xmlns='http://www.w3.org/2000/svg' width='100' height='50'>"
        "<rect width='50' height='50' fill='red'/><rect x='50' width='50' height='50' fill='lime'/></svg>"), 0);
    ASSERT_EQ(write_text_file_atomic("temp/ledger-impl-poster-blue.svg",
        "<svg xmlns='http://www.w3.org/2000/svg' width='100' height='50'>"
        "<rect width='100' height='50' fill='blue'/></svg>"), 0);
    load("<!doctype html><style>html,body{margin:0}video{display:block;width:100px;height:100px;"
         "object-fit:contain;background:#123456}</style>"
         "<video id='video' poster='ledger-impl-poster.svg'></video>");
    ASSERT_NE(document, nullptr);
    DomElement* video = element("video");
    ASSERT_NE(video, nullptr);
    ASSERT_NE(video->embed, nullptr);
    ASSERT_NE(video->embed->poster, nullptr);
    ViewBlock* view = lam::view_require_block(static_cast<View*>(video));
    EXPECT_EQ(render_media_image_surface(view), video->embed->poster.get());
    for (int phase = 0; phase < 4; phase++) {
        SCOPED_TRACE(phase);
        if (phase > 0) {
            ASSERT_TRUE(video->set_attribute("poster", phase == 1 ? "ledger-impl-poster-blue.svg"
                : phase == 2 ? "" : "ledger-impl-no-such-poster.svg"));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, true);
        }
        char output[80];
        snprintf(output, sizeof(output), "temp/ledger-impl-poster-native-%d.png", phase);
        render_html_doc(&ui, document->view_tree, output);
        ASSERT_FALSE(ui.render_failed);
        int width, height, channels;
        unsigned char* pixels = image_load(output, &width, &height, &channels, 4);
        ASSERT_NE(pixels, nullptr);
        ASSERT_GE(width, 100);
        ASSERT_GE(height, 100);
        const unsigned char* left = pixels + (50 * width + 25) * 4;
        const unsigned char* right = pixels + (50 * width + 75) * 4;
        const unsigned char* letterbox = pixels + (10 * width + 25) * 4;
        EXPECT_EQ(left[0], phase == 0 ? 255 : phase == 1 ? 0 : 0x12);
        EXPECT_EQ(left[1], phase < 2 ? 0 : 0x34);
        EXPECT_EQ(left[2], phase == 0 ? 0 : phase == 1 ? 255 : 0x56);
        EXPECT_EQ(right[0], phase < 2 ? 0 : 0x12);
        EXPECT_EQ(right[1], phase == 0 ? 255 : phase == 1 ? 0 : 0x34);
        EXPECT_EQ(right[2], phase == 0 ? 0 : phase == 1 ? 255 : 0x56);
        EXPECT_EQ(letterbox[0], 0x12);
        EXPECT_EQ(letterbox[1], 0x34);
        EXPECT_EQ(letterbox[2], 0x56);
        image_free(pixels);
    }
    EXPECT_EQ(video->embed->poster, nullptr);
}

TEST_F(DynamicLayoutTest, VideoPosterUsesImagePaintBeforePreloadedPlayback) {
    ASSERT_EQ(write_text_file_atomic("temp/ledger-impl-preload-poster.svg",
        "<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'>"
        "<rect width='10' height='10' fill='red'/></svg>"), 0);
    load("<!doctype html><style>html,body{margin:0}video{display:block;width:100px;height:100px}</style>"
         "<video id='video' preload='none' src='../test/media/test_video_audio.mp4' "
         "poster='ledger-impl-preload-poster.svg'></video>");
    ASSERT_NE(document, nullptr);
    DomElement* video = element("video");
    ASSERT_NE(video, nullptr);
    ASSERT_NE(video->embed, nullptr);
    ASSERT_NE(video->embed->poster, nullptr);
    ViewBlock* view = lam::view_require_block(static_cast<View*>(video));
    EXPECT_EQ(render_media_image_surface(view), video->embed->poster.get());
    render_html_doc(&ui, document->view_tree, "temp/ledger-impl-preload-native.png");
    ASSERT_FALSE(ui.render_failed);
    int width, height, channels;
    unsigned char* pixels = image_load("temp/ledger-impl-preload-native.png", &width, &height, &channels, 4);
    ASSERT_NE(pixels, nullptr);
    const unsigned char* pixel = pixels + (50 * width + 50) * 4;
    EXPECT_EQ(pixel[0], 255);
    EXPECT_EQ(pixel[1], 0);
    EXPECT_EQ(pixel[2], 0);
    image_free(pixels);
}

TEST_F(DynamicLayoutTest, VideoPosterSharesImageFitAndAncestorClip) {
    ASSERT_EQ(write_text_file_atomic("temp/ledger-impl-clipped-poster.svg",
        "<svg xmlns='http://www.w3.org/2000/svg' width='100' height='50'>"
        "<rect width='50' height='50' fill='red'/><rect x='50' width='50' height='50' fill='lime'/></svg>"), 0);
    load("<!doctype html><style>html,body{margin:0;background:white}"
         "#clip{width:75px;height:100px;overflow:hidden}"
         "video{display:block;width:100px;height:100px;object-fit:cover}"
         "</style><div id='clip'><video poster='ledger-impl-clipped-poster.svg'></video></div>");
    ASSERT_NE(document, nullptr);
    render_html_doc(&ui, document->view_tree, "temp/ledger-impl-poster-clipped.png");
    ASSERT_FALSE(ui.render_failed);
    int width, height, channels;
    unsigned char* pixels = image_load("temp/ledger-impl-poster-clipped.png", &width, &height, &channels, 4);
    ASSERT_NE(pixels, nullptr);
    const unsigned char* left = pixels + (10 * width + 25) * 4;
    const unsigned char* right = pixels + (10 * width + 60) * 4;
    const unsigned char* outside = pixels + (10 * width + 85) * 4;
    EXPECT_EQ(left[0], 255); EXPECT_EQ(left[1], 0);
    EXPECT_EQ(right[0], 0); EXPECT_EQ(right[1], 255);
    EXPECT_EQ(outside[0], 255); EXPECT_EQ(outside[1], 255); EXPECT_EQ(outside[2], 255);
    image_free(pixels);
}

TEST_F(DynamicLayoutTest, StandardSpaceEvenlyDistributesEdgeAndInteriorGaps) {
    load("<!doctype html><style>html,body{margin:0}"
         "#row{display:flex;justify-content:space-evenly;width:400px}"
         "#row>div{width:40px;height:10px;flex:none}</style>"
         "<div id='row'><div id='one'></div><div id='two'></div><div id='three'></div></div>");
    ASSERT_NE(document, nullptr);
    for (float width : {400.0f, 200.0f}) {
        if (width == 200.0f) {
            ASSERT_TRUE(element("row")->set_attribute("style", "width:200px"));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, true);
        }
        float gap = (width - 120.0f) / 4.0f;
        float expected_x = gap;
        for (const char* id : {"one", "two", "three"}) {
            DomElement* child = element(id);
            ASSERT_NE(child, nullptr);
            EXPECT_FLOAT_EQ(child->x, expected_x);
            expected_x += 40.0f + gap;
        }
    }
}

TEST_F(DynamicLayoutTest, FloatPrescanUsesActualGeometryAndFlowOrder) {
    load("<!doctype html><style>html,body{margin:0}.section{width:320px;height:100px}"
         ".floating{float:left;width:180px;height:30px}"
         ".box{display:inline-block;width:100px;height:10px;vertical-align:top}"
         "</style><div class='section'><div id='early' class='floating'></div>"
         "<span id='earlyBox' class='box'></span></div>"
         "<div class='section'><span></span><div id='empty' class='floating'></div>"
         "<span id='emptyBox' class='box'></span></div>"
         "<div class='section'><div style='height:20px'></div>"
         "<div id='late' class='floating'></div><span id='lateBox' class='box'></span></div>");
    ASSERT_NE(document, nullptr);
    for (float width : {180.0f, 40.0f, 220.0f}) {
        for (const char* id : {"early", "empty", "late"}) {
            SCOPED_TRACE(::testing::Message() << id << " width=" << width);
            DomElement* floating = element(id);
            ASSERT_NE(floating, nullptr);
            if (width != 180.0f) {
                char style[48];
                snprintf(style, sizeof(style), "width:%.0fpx", width);
                ASSERT_TRUE(floating->set_attribute("style", style));
            }
        }
        if (width != 180.0f) {
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, true);
        }
        for (const char* id : {"early", "empty", "late"}) {
            SCOPED_TRACE(::testing::Message() << id << " width=" << width);
            DomElement* floating = element(id);
            char box_id[24];
            snprintf(box_id, sizeof(box_id), "%sBox", id);
            DomElement* box = element(box_id);
            ASSERT_NE(box, nullptr);
            EXPECT_FLOAT_EQ(floating->width, width);
            EXPECT_FLOAT_EQ(floating->x, 0.0f);
            EXPECT_FLOAT_EQ(floating->y, strcmp(id, "late") == 0 ? 20.0f : 0.0f);
            EXPECT_EQ(floating->float_prelaid(), strcmp(id, "late") != 0);
            EXPECT_FLOAT_EQ(box->x, width);
        }
    }
}

TEST_F(DynamicLayoutTest, MatchParentTracksParentDirection) {
    load_alignment_matrix("match", "");
    ASSERT_NE(document, nullptr);
    check_alignment(false);
    for (int i = 0; i < 16; i++) {
        char id[24];
        snprintf(id, sizeof(id), "parent%d", i);
        ASSERT_TRUE(element(id)->set_attribute("dir", i % 4 >= 2 ? "ltr" : "rtl"));
    }
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    check_alignment(true);
}

TEST_F(DynamicLayoutTest, MatchParentAfterClassAndWidthChanges) {
    load_alignment_matrix("center", "width:50%");
    ASSERT_NE(document, nullptr);
    for (int i = 0; i < 16; i++) {
        char id[24];
        snprintf(id, sizeof(id), "child%d", i);
        ASSERT_TRUE(element(id)->set_attribute("class", "match"));
    }
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    check_alignment(false);
    for (int i = 0; i < 16; i++) {
        char id[24];
        snprintf(id, sizeof(id), "parent%d", i);
        ASSERT_TRUE(element(id)->remove_attribute("style"));
    }
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    check_alignment(false);
}

TEST_F(DynamicLayoutTest, SuppressedTableMarkersDoNotSplitInlineContent) {
    load("<!doctype html><body><div><span id='wrapper'><span>a</span>"
         "<span id='removed' style='display:table-column-group'></span> "
         "<span id='column' style='display:table-column-group'></span>"
         "<span id='caption' style='display:table-caption'></span>"
         "<span id='tail'>bc d</span></span></div></body>");
    ASSERT_NE(document, nullptr);
    for (int pass = 0; pass < 2; pass++) {
        const char* markers[] = {"column", "caption"};
        for (const char* id : markers) {
            SCOPED_TRACE(id);
            DomElement* marker = element(id);
            ASSERT_NE(marker, nullptr);
            EXPECT_FLOAT_EQ(marker->width, 0.0f);
            EXPECT_FLOAT_EQ(marker->height, 0.0f);
        }
        DomElement* tail = element("tail");
        ASSERT_NE(tail, nullptr);
        EXPECT_GT(tail->width, 0.0f);
        EXPECT_NEAR(tail->y, element("wrapper")->first_child->y, 1.0f);
        print_view_tree_json(lam::view_require_element(document->view_tree->root), nullptr,
                             "temp/radiant_dynamic_layout.json");
        char* snapshot = read_text_file("temp/radiant_dynamic_layout.json");
        ASSERT_NE(snapshot, nullptr);
        EXPECT_EQ(strstr(snapshot, "::anon-"), nullptr);
        EXPECT_NE(strstr(snapshot, "table-column-group"), nullptr);
        EXPECT_NE(strstr(snapshot, "bc d"), nullptr);
        mem_free(snapshot);
        if (pass == 0) {
            DomElement* removed = element("removed");
            ASSERT_TRUE(removed->parent->as_element()->remove_child(removed));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, true);
        }
    }
}

TEST_F(DynamicLayoutTest, WhitespaceBeforeOrphanedTableContent) {
    load("<!doctype html><body style='font-size:32px'><div>"
         "<span id='actual'>a <span style='display:table-cell'>b</span>c d</span>"
         "</div><div><span id='reference'>a bc d</span></div></body>");
    ASSERT_NE(document, nullptr);
    EXPECT_NEAR(element("actual")->width, element("reference")->width, 0.2f);
}

TEST_F(DynamicLayoutTest, GeneratedTableCellRemainsInItsInlineRun) {
    load("<!doctype html><style>#actual:after{content:' cd';display:table-cell}</style>"
         "<body style='font:32px monospace;white-space:pre-wrap'><div style='width:10em'>"
         "<span id='removed' style='float:left;width:80%;height:.5em'></span>"
         "<span id='actual'>a <script>ignored</script> <span style='display:table-cell'>b</span></span>"
         "</div><div><span id='reference'>a  b cd</span></div></body>");
    ASSERT_NE(document, nullptr);
    DomElement* removed = element("removed");
    ASSERT_TRUE(removed->parent->as_element()->remove_child(removed));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    EXPECT_NEAR(element("actual")->width, element("reference")->width, 0.2f);
}

TEST_F(DynamicLayoutTest, GeneratedTableCellsKeepOriginatingCountersAcrossReflow) {
    load("<!doctype html><style>#actual{counter-reset:part 7}"
         "#actual:before,#actual:after{content:counter(part);counter-increment:part;display:table-cell}"
         "</style><body><span id='actual'><span style='display:table-cell'>b</span></span></body>");
    ASSERT_NE(document, nullptr);
    for (int pass = 0; pass < 2; pass++) {
        DomElement* actual = element("actual");
        ASSERT_NE(actual->pseudo_prop(), nullptr);
        DomElement* generated[] = {actual->pseudo_prop()->before, actual->pseudo_prop()->after};
        const char* expected[] = {"8", "9"};
        for (int i = 0; i < 2; i++) {
            ASSERT_NE(generated[i], nullptr);
            ASSERT_NE(generated[i]->first_child, nullptr);
            ASSERT_TRUE(generated[i]->first_child->is_text());
            EXPECT_STREQ(generated[i]->first_child->as_text()->text, expected[i]);
            EXPECT_GT(generated[i]->width, 0.0f);
        }
        if (pass == 0) {
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, true);
        }
    }
}

TEST_F(DynamicLayoutTest, AbsoluteInsetsTransferPreferredAspectRatio) {
    load("<!doctype html><style>body{margin:0}div{display:flex;box-sizing:border-box}"
         "#parent{position:absolute;width:400px;height:300px}"
         "#child{position:absolute;inset:5%;aspect-ratio:3}</style>"
         "<div id='parent'><div id='child'></div></div>");
    ASSERT_NE(document, nullptr);
    ASSERT_NE(element("child"), nullptr);
    EXPECT_FLOAT_EQ(element("child")->width, 360.0f);
    EXPECT_FLOAT_EQ(element("child")->height, 120.0f);
}

TEST_F(DynamicLayoutTest, ColumnFlexTransfersStretchedWidthThroughAspectRatio) {
    load("<!doctype html><style>.parent{position:absolute;display:flex;flex-direction:column;"
         "width:100px;height:100px}.parent>div{display:flex;aspect-ratio:2}</style>"
         "<div class='parent'><div id='min-width' style='min-width:40px'></div></div>"
         "<div class='parent'><div id='min-height' style='min-height:40px'></div></div>"
         "<div class='parent' style='align-items:start'>"
         "<div id='start' style='min-width:40px'></div></div>"
         "<div class='parent'><div id='max-width' style='max-width:40px'></div></div>");
    ASSERT_NE(document, nullptr);
    const char* ids[] = {"min-width", "min-height", "start", "max-width"};
    const float widths[] = {100.0f, 100.0f, 40.0f, 40.0f};
    for (int i = 0; i < 4; i++) {
        SCOPED_TRACE(ids[i]);
        ASSERT_NE(element(ids[i]), nullptr);
        EXPECT_FLOAT_EQ(element(ids[i])->width, widths[i]);
        EXPECT_FLOAT_EQ(element(ids[i])->height, widths[i] / 2.0f);
    }
}

TEST_F(DynamicLayoutTest, ColumnFlexMinimumHeightDoesNotShrinkNaturalContents) {
    load("<!doctype html><style>body{margin:0}.column{display:flex;flex-direction:column;min-height:800px}"
         "#header{overflow:hidden;padding:20px 0}#header div{height:300px}"
         "#main div{height:1000px}.footer{height:100px}#grow{flex:1}</style>"
         "<div id='tall' class='column'><header id='header'><div></div></header>"
         "<main id='main'><div></div></main><footer id='footer' class='footer'></footer></div>"
         "<div id='short' class='column'><div id='grow'></div><div class='footer'></div></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_FLOAT_EQ(element("header")->height, 340.0f);
    EXPECT_FLOAT_EQ(element("main")->height, 1000.0f);
    EXPECT_FLOAT_EQ(element("footer")->height, 100.0f);
    EXPECT_FLOAT_EQ(element("tall")->height, 1440.0f);
    EXPECT_FLOAT_EQ(element("short")->height, 800.0f);
    EXPECT_FLOAT_EQ(element("grow")->height, 700.0f);
}

TEST_F(DynamicLayoutTest, NestedAutoColumnIncludesGrandchildFlexBasis) {
    load("<!doctype html><style>body{margin:0}div{display:flex;flex-direction:column;box-sizing:border-box}"
         "#root{position:absolute;width:100px;min-height:100px;max-height:500px}"
         "#inner{min-height:100px;max-height:500px;flex-grow:1}"
         "#basis{flex-basis:200px;flex-grow:1}#fixed{height:100px}</style>"
         "<div id='root'><div id='inner'><div id='basis'></div><div id='fixed'></div></div></div>");
    ASSERT_NE(document, nullptr);
    for (int pass = 0; pass < 2; pass++) {
        SCOPED_TRACE(pass);
        EXPECT_FLOAT_EQ(element("root")->height, 300.0f);
        EXPECT_FLOAT_EQ(element("inner")->height, 300.0f);
        EXPECT_FLOAT_EQ(element("basis")->height, 200.0f);
        EXPECT_FLOAT_EQ(element("fixed")->height, 100.0f);
        EXPECT_FLOAT_EQ(element("fixed")->y, 200.0f);
        layout_html_doc(&ui, document, false);
    }
}

TEST_F(DynamicLayoutTest, ColumnFlexShrinksWithinAutomaticMaxHeight) {
    load("<!doctype html><style>div{display:flex;flex-direction:column}"
         "#parent{max-height:100px;width:100px}</style>"
         "<div id='parent'><div id='first' style='flex-basis:100px'></div>"
         "<div id='second' style='height:50px'></div></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_NEAR(element("first")->height, 200.0f / 3.0f, 0.1f);
    EXPECT_NEAR(element("second")->height, 100.0f / 3.0f, 0.1f);
}

TEST_F(DynamicLayoutTest, ColumnFlexZeroBasisDoesNotExpandToOverflowingContent) {
    load("<!doctype html><style>div{display:flex;flex-direction:column}</style>"
         "<div style='width:200px'><div id='item' "
         "style='overflow:hidden;padding:20px;flex-basis:0px'>"
         "<div style='height:200px;flex-shrink:0'></div></div></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_FLOAT_EQ(element("item")->height, 40.0f);
}

TEST_F(DynamicLayoutTest, NestedRowSubgridProjectsDescendantsAcrossCards) {
    load("<!doctype html><style>body{margin:0}main{display:grid;width:400px;"
        "grid-template-columns:repeat(2,minmax(0,1fr));grid-template-rows:repeat(2,auto auto auto 1fr);row-gap:24px}"
        "section,article,header{display:grid;grid-template-rows:subgrid}"
        "section{grid-row:span 4}article{grid-row:1/-1;height:100%;row-gap:24px}"
        "header{grid-row:1/4;min-height:0}footer{grid-row:4;height:70px}"
        "h1{margin:0;height:20px}p{margin:0;height:50px}div{height:30px}</style>"
        "<main id='plans'><section><article><header><h1></h1><p id='price'></p><div></div></header>"
        "<footer id='features'></footer></article></section>"
        "<section><article><header><h1 style='height:32px'></h1><p></p><div></div></header><footer></footer></article></section>"
        "<section id='later'><article><header><h1></h1><p style='height:80px'></p><div></div></header><footer></footer></article></section>"
        "<section><article><header><h1></h1><p></p><div id='button'></div></header><footer style='height:85px'></footer></article></section></main>");
    ASSERT_NE(document, nullptr);
    EXPECT_FLOAT_EQ(element("plans")->height, 580.0f);
    EXPECT_FLOAT_EQ(element("price")->y, 56.0f);
    EXPECT_FLOAT_EQ(element("features")->y, 184.0f);
    EXPECT_FLOAT_EQ(element("later")->y, 293.0f);
    EXPECT_FLOAT_EQ(element("button")->y, 148.0f);
}

TEST_F(DynamicLayoutTest, RowSubgridCentersGapAndClampsOutsideLines) {
    load("<!doctype html><main style='display:grid;grid-template-rows:40px [middle] 60px;row-gap:20px'>"
        "<section style='display:grid;grid-template-rows:subgrid;grid-row:1/-1;row-gap:0'>"
        "<div id='first' style='grid-row:1'></div><div id='last' style='grid-row:middle/5'></div>"
        "</section></main>");
    ASSERT_NE(document, nullptr);
    EXPECT_FLOAT_EQ(element("first")->height, 50.0f);
    EXPECT_FLOAT_EQ(element("last")->y, 50.0f);
    EXPECT_FLOAT_EQ(element("last")->height, 70.0f);
}

TEST_F(DynamicLayoutTest, NestedGridUsesAssignedStretchHeight) {
    load("<!doctype html><div style='display:grid;width:100px;height:100px'>"
         "<div style='display:grid;grid-template-rows:1fr 1fr'>"
         "<div id='first'></div><div id='second'></div></div></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_FLOAT_EQ(element("first")->height, 50.0f);
    EXPECT_FLOAT_EQ(element("second")->height, 50.0f);
}

TEST_F(DynamicLayoutTest, RowFlexKeepsTheWrappedHeightOfANestedRatioColumn) {
    load("<!doctype html><style>body{margin:0;font:16px/20px monospace}"
         "#outer{display:flex;align-items:start}.item{display:flex;aspect-ratio:2;max-width:40px}"
         "</style><div id='outer'>"
         "<div id='column' class='item' style='flex-direction:column'>abc def ghi</div>"
         "<div id='row' class='item'>abc def ghi</div></div>");
    DomElement* column = element("column");
    DomElement* row = element("row");
    ASSERT_NE(column, nullptr);
    ASSERT_NE(row, nullptr);
    EXPECT_FLOAT_EQ(column->width, 40.0f);
    EXPECT_FLOAT_EQ(column->height, 60.0f);
    EXPECT_FLOAT_EQ(row->width, 40.0f);
    EXPECT_FLOAT_EQ(row->height, 20.0f);
}

TEST_F(DynamicLayoutTest, GridScrollBoundsUseFinalContentGrownRows) {
    load("<!doctype html><style>body{margin:0}#grid{display:grid;"
         "grid-template-columns:240px 1fr;grid-template-rows:1fr auto}"
         "#sidebar{grid-row:1/3;max-height:800px;overflow:auto}"
         "#content{overflow-x:auto}#content div{height:1400px}</style>"
         "<div id='grid'><aside id='sidebar'><div style='height:1200px'></div></aside>"
         "<main id='content'><div></div></main><footer>Footer</footer></div>");
    ASSERT_NE(document, nullptr);
    DomElement* content = element("content");
    DomElement* sidebar = element("sidebar");
    ASSERT_NE(content, nullptr);
    ASSERT_NE(sidebar, nullptr);
    ASSERT_NE(content->scroller, nullptr);
    EXPECT_FLOAT_EQ(content->height, 1400.0f);
    EXPECT_FALSE(content->scroll()->has_clip);
    Bound clip = {};
    ASSERT_TRUE(layout_block_overflow_clip(lam::view_require_block(sidebar), &clip));
    EXPECT_FLOAT_EQ(clip.bottom, sidebar->height);
    EXPECT_FLOAT_EQ(sidebar->height, 800.0f);
}

TEST_F(DynamicLayoutTest, GridPercentagePaddingUsesAreaWidth) {
    load("<!doctype html><div style='display:grid;width:200px'>"
         "<div id='item' style='display:flex;width:50%;padding:3%;box-sizing:border-box'>"
         "</div></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_FLOAT_EQ(element("item")->width, 100.0f);
    EXPECT_FLOAT_EQ(element("item")->height, 12.0f);
}

TEST_F(DynamicLayoutTest, GridStyleReplacementClearsRemovedPadding) {
    load("<!doctype html><div style='display:grid;width:200px;height:100px;"
         "grid-template-areas:\"photo\"'>"
         "<div id='item' style='grid-area:photo;padding:5px;border:2px solid'></div></div>");
    DomElement* item = element("item");
    ASSERT_NE(item, nullptr);
    ASSERT_NE(item->bound, nullptr);
    EXPECT_FLOAT_EQ(item->bound->padding.left, 5.0f);
    ASSERT_TRUE(item->set_attribute("style",
        "grid-area:photo;width:calc(100% - 20px);height:50%"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    ASSERT_NE(item->bound, nullptr);
    EXPECT_FLOAT_EQ(item->bound->padding.left, 0.0f);
    EXPECT_FLOAT_EQ(item->width, 180.0f);
}

TEST_F(DynamicLayoutTest, SvgNaturalRatioTransfersDefiniteHeightInFlowAndFlex) {
    load("<!doctype html><style>body{margin:0}svg{height:16px;width:auto;flex-shrink:0}"
         "#row{display:flex;width:200px}#flow{width:200px}</style>"
         "<div id='row'><svg id='flex-svg' viewBox='0 0 448 512'></svg></div>"
         "<div id='flow'><svg id='flow-svg' viewBox='0 0 448 512'></svg></div>");
    ASSERT_NE(document, nullptr);
    const char* ids[] = {"flex-svg", "flow-svg"};
    for (const char* id : ids) {
        SCOPED_TRACE(id);
        DomElement* svg = element(id);
        ASSERT_NE(svg, nullptr);
        EXPECT_FLOAT_EQ(svg->width, 14.0f);
        EXPECT_FLOAT_EQ(svg->height, 16.0f);
    }
}

TEST_F(DynamicLayoutTest, GridAbsoluteChildRetainsGridLineContainingBlock) {
    load("<!doctype html><div style='display:grid;position:absolute;"
         "grid-template-columns:40px 40px 40px;grid-template-rows:40px 40px 40px;"
         "padding:10px 20px 30px 40px'>"
         "<div id='item' style='position:absolute;grid-row-end:1;"
         "top:1px;bottom:2px;right:3px;left:4px'></div></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_FLOAT_EQ(element("item")->height, 7.0f);
    EXPECT_FLOAT_EQ(element("item")->y, 1.0f);
}

TEST_F(DynamicLayoutTest, GridProjectsDeferredGeneratedAndAuthoredChildren) {
    // relevance styles defer generated boxes until the contents wrapper is visited.
    load("<!doctype html><style>body{margin:0;content-visibility:visible}"
         ".grid{display:grid;position:relative;grid-template-columns:40px 60px;grid-auto-rows:30px}"
         ".contents{display:contents}.contents::before{content:'x';display:block;width:17px;height:12px}"
         "#authored{width:24px;height:13px}#positioned{position:absolute;grid-column:2;grid-row:1;"
         "top:3px;left:4px;width:10px;height:11px}</style>"
         "<div class='grid'><span id='wrap' class='contents'><b id='authored'></b></span>"
         "<span id='positioned'></span></div>"
         "<div class='grid' id='only'><span id='emptied' class='contents'></span></div>");
    ASSERT_NE(document, nullptr);
    for (const char* id : {"wrap", "emptied"}) {
        SCOPED_TRACE(id);
        DomElement* wrapper = element(id);
        ASSERT_NE(wrapper, nullptr);
        ASSERT_NE(wrapper->pseudo_prop(), nullptr);
        DomElement* before = wrapper->pseudo_prop()->before;
        ASSERT_NE(before, nullptr);
        EXPECT_FLOAT_EQ(before->x, 0.0f);
        EXPECT_FLOAT_EQ(before->width, 17.0f);
    }
    ASSERT_NE(element("authored"), nullptr);
    EXPECT_FLOAT_EQ(element("authored")->x, 40.0f);
    ASSERT_NE(element("positioned"), nullptr);
    EXPECT_FLOAT_EQ(element("positioned")->x, 44.0f);
    EXPECT_FLOAT_EQ(element("positioned")->y, 3.0f);
    ASSERT_NE(element("only"), nullptr);
    EXPECT_FLOAT_EQ(element("only")->height, 30.0f);
}

TEST_F(DynamicLayoutTest, OverflowingAtomicInlineFitsBeforeOutsideFloat) {
    load("<!doctype html><style>#wrap{width:600px;border:1px solid}"
         "#float{float:right;width:18%;height:160px}#narrow{width:80%}"
         "textarea{width:100%;height:100px}</style>"
         "<div id='wrap'><div id='float'></div><div id='narrow'>"
         "<textarea id='control'></textarea></div></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_FLOAT_EQ(element("control")->y, 0.0f);
}

struct TextareaSelectionRects {
    uint32_t count;
    float first_y;
    float last_y;
};

static void record_textarea_selection_rect(float x, float y, float width, float height,
                                           void* userdata) {
    TextareaSelectionRects* rects = (TextareaSelectionRects*)userdata;
    if (rects->count == 0) rects->first_y = y;
    rects->last_y = y;
    rects->count++;
}

TEST_F(DynamicLayoutTest, HiddenTextareaHasNoEditingGeometryAfterValueWrite) {
    load("<!doctype html><textarea id='control' hidden style='display:none'></textarea>");
    DomElement* control = element("control");
    ASSERT_NE(control, nullptr);

    // Setting a live value can publish a caret even when the control has no box.
    tc_set_value(control, "camera", 6);
    ASSERT_NE(document->state, nullptr);
    EXPECT_EQ(focus_get(document->state), nullptr);
    EXPECT_EQ(caret_get_view(document->state), control);
    ASSERT_EQ(control->view_type, RDT_VIEW_NONE);

    EditingCaretRect caret = {};
    caret.valid = true;
    EXPECT_FALSE(editing_geometry_text_control_caret_rect(&ui, control, 6, &caret));
    EXPECT_FALSE(caret.valid);

    TextareaSelectionRects rects = {};
    EXPECT_FALSE(editing_geometry_text_control_for_each_selection_rect(&ui,
        control, 0, 6, record_textarea_selection_rect, &rects));
    EXPECT_EQ(rects.count, 0u);

    uint32_t offset = 0;
    EXPECT_FALSE(editing_geometry_text_control_offset_for_point(&ui, control, 0, 0, &offset));
    EXPECT_FALSE(editing_geometry_textarea_line_destination(&ui, control, 6,
        "moveLineBackward", &offset));
}

TEST_F(DynamicLayoutTest, TextareaCaretAndHitTestingFollowSoftWrap) {
    load("<!doctype html><style>body{margin:0}textarea{font:16px monospace;"
         "width:80px;height:180px;padding:4px}</style>"
         "<textarea id='control'>abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ</textarea>");
    DomElement* control = element("control");
    ASSERT_NE(control, nullptr);
    DocState* state = radiant_document_ensure_state(document, "test textarea affinity");
    ASSERT_NE(state, nullptr);
    tc_ensure_init(control);
    EditingCaretRect first = {};
    ASSERT_TRUE(editing_geometry_text_control_caret_rect(&ui, control, 0, &first));

    // Find a caret inside the second visual line without depending on the font's advance.
    uint32_t second_line = 0;
    EditingCaretRect caret = {};
    for (uint32_t offset = 1; offset < 52; offset++) {
        ASSERT_TRUE(editing_geometry_text_control_caret_rect(&ui, control, offset, &caret));
        if (caret.y > first.y && caret.x > first.x) { second_line = offset; break; }
    }
    ASSERT_GT(second_line, 0u);
    uint32_t hit = 0;
    ASSERT_TRUE(editing_geometry_text_control_offset_for_point(&ui, control,
        caret.x + 0.1f, caret.y + 2.0f, &hit));
    EXPECT_EQ(hit, second_line);

    uint32_t next = 0, previous = 0;
    ASSERT_TRUE(editing_geometry_textarea_line_destination(&ui, control, second_line,
        "moveLineForward", &next));
    EXPECT_GT(next, second_line);
    ASSERT_TRUE(editing_geometry_textarea_line_destination(&ui, control, next,
        "moveLineBackward", &previous));
    EXPECT_EQ(previous, second_line);

    // Composition adds provisional text without changing the control's live value.
    const char* composed = "xabcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    EditingCaretRect composed_caret = {};
    ASSERT_TRUE(editing_geometry_text_control_caret_rect_for_value(&ui, control,
        composed, (uint32_t)strlen(composed), second_line + 1, &composed_caret));
    EXPECT_FLOAT_EQ(composed_caret.y, caret.y);
    TextareaSelectionRects rects = {};
    ASSERT_TRUE(editing_geometry_text_control_for_each_selection_rect_for_value(&ui,
        control, composed, (uint32_t)strlen(composed), 0, second_line + 1,
        record_textarea_selection_rect, &rects));
    EXPECT_GE(rects.count, 2u);
    EXPECT_GT(rects.last_y, rects.first_y);

    // End and the beginning of the following line share one logical offset.
    uint32_t end = 0;
    ASSERT_TRUE(editing_geometry_textarea_line_destination(&ui, control, second_line,
        "moveLineEnd", &end));
    ASSERT_GT(end, second_line);
    state_store_caret_collapse_to_view_offset(state, control, end);
    tc_sync_selection_to_form(control, state);
    EditingCaretRect edge = {};
    ASSERT_TRUE(editing_geometry_text_control_caret_rect(&ui, control, end, &edge));
    EXPECT_FLOAT_EQ(edge.y, caret.y);
    EXPECT_GT(edge.x, caret.x);
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    ASSERT_TRUE(editing_geometry_textarea_line_destination(&ui, control, end,
        "moveLineEnd", &next));
    EXPECT_EQ(next, end);
    ASSERT_TRUE(editing_geometry_textarea_line_destination(&ui, control, end,
        "moveLineStart", &previous));
    EXPECT_EQ(previous, second_line - 1);

    float next_y = caret.y + (caret.y - first.y);
    ASSERT_TRUE(editing_geometry_text_control_offset_for_point(&ui, control,
        first.x, next_y + 2.0f, &hit));
    ASSERT_EQ(hit, end);
    EditingCaretRect current = {};
    ASSERT_TRUE(editing_geometry_text_control_caret_rect(&ui, control, end, &current));
    EXPECT_FLOAT_EQ(current.y, caret.y);
    state_store_caret_collapse_to_view_offset(state, control, hit);
    ASSERT_TRUE(editing_geometry_text_control_caret_rect(&ui, control, hit, &current));
    EXPECT_FLOAT_EQ(current.y, next_y);
    EXPECT_FLOAT_EQ(current.x, first.x);
    ASSERT_TRUE(editing_geometry_text_control_offset_for_point(&ui, control,
        edge.x, edge.y + 2.0f, &hit));
    ASSERT_EQ(hit, end);
    state_store_selection_start_pointer(state, control, hit);
    ASSERT_TRUE(editing_geometry_text_control_caret_rect(&ui, control, hit, &current));
    EXPECT_FLOAT_EQ(current.y, caret.y);
    EXPECT_EQ(control->form_storage()->selection_start, end);
    tc_set_selection_range(control, end, end, 0);
    ASSERT_TRUE(editing_geometry_text_control_caret_rect(&ui, control, end, &current));
    EXPECT_FLOAT_EQ(current.y, next_y);
}

TEST_F(DynamicLayoutTest, BoxlessElementsDoNotModifyCounters) {
    load("<!doctype html><style>#result:before{content:counter(x)}</style>"
         "<div><span style='counter-reset:x 6'></span>"
         "<span style='display:contents;counter-reset:x 666;counter-increment:x'></span>"
         "<span style='display:contents;counter-set:x 666'></span>"
         "<span id='result' style='counter-increment:x'></span></div>");
    ASSERT_NE(document, nullptr);
    ASSERT_NE(element("result")->pseudo_prop(), nullptr);
    DomElement* before = element("result")->pseudo_prop()->before;
    ASSERT_NE(before, nullptr);
    ASSERT_NE(before->first_child, nullptr);
    EXPECT_STREQ(before->first_child->as_text()->text, "7");
}

TEST_F(DynamicLayoutTest, TextBalanceLineBudgetExcludesBorder) {
    load("<!doctype html><div id='test' style='border:1px solid;"
         "font:15px/18px monospace;width:20ch;text-wrap:balance;overflow-wrap:anywhere'>"
         "Interconnect your build</div>");
    ASSERT_NE(document, nullptr);
    EXPECT_FLOAT_EQ(element("test")->height, 38.0f);
}

TEST_F(DynamicLayoutTest, GeneratedCountersKeepImagesAndTextInOrderAcrossReflow) {
    load(R"HTML(<!doctype html><style>
        #host::before { counter-increment: part; content: "[" counter(part)
          url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='12' height='12'%3E%3Crect width='12' height='12'/%3E%3C/svg%3E")
          attr(data-label) "]"; }
        </style><div id="host" data-label="label" style="counter-reset: part 7"></div>)HTML");
    DomElement* host = element("host");
    ASSERT_NE(host, nullptr);
    for (const char* expected : {"[8", "[4", "[8"}) {
        bool reset_to_seven = strcmp(expected, "[8") == 0;
        ASSERT_TRUE(host->set_attribute("style", reset_to_seven ? "counter-reset: part 7" : "counter-reset: part 3"));
        ASSERT_TRUE(host->set_attribute("data-label", reset_to_seven ? "label" : "updated"));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        ASSERT_NE(host->pseudo_prop(), nullptr);
        DomElement* before = host->pseudo_prop()->before;
        ASSERT_NE(before, nullptr);
        DomNode* prefix = before->first_child;
        ASSERT_NE(prefix, nullptr);
        ASSERT_TRUE(prefix->is_text());
        EXPECT_STREQ(prefix->as_text()->text, expected);
        DomNode* image = prefix->next_sibling;
        ASSERT_NE(image, nullptr);
        ASSERT_TRUE(image->is_element());
        EXPECT_EQ(image->as_element()->tag(), MARKUP_NAME_IMG);
        EXPECT_FLOAT_EQ(image->width, 12.0f);
        EXPECT_FLOAT_EQ(image->height, 12.0f);
        DomNode* suffix = image->next_sibling;
        ASSERT_NE(suffix, nullptr);
        ASSERT_TRUE(suffix->is_text());
        EXPECT_STREQ(suffix->as_text()->text, reset_to_seven ? "label]" : "updated]");
        EXPECT_EQ(suffix->next_sibling, nullptr);
    }
}

TEST_F(DynamicLayoutTest, TableColumnOwnersFollowSpansAndRelayout) {
    load("<!doctype html><style>table{border-collapse:collapse}td{padding:0;border:1px solid}</style>"
         "<table id='table'><colgroup id='group'><col id='first' span='2'><col id='last'></colgroup>"
         "<colgroup id='empty' span='2'></colgroup><tr><td rowspan='2'>a</td><td colspan='2'>b</td>"
         "<td id='fourth'>c</td></tr><tr><td id='second'>d</td><td id='third'>e</td></tr></table>");
    auto check = [&](const char* id, int index, const char* column, const char* group) {
        SCOPED_TRACE(id);
        auto* cell = lam::view_require<RDT_VIEW_TABLE_CELL>(element(id));
        ASSERT_NE(cell->cell(), nullptr);
        EXPECT_EQ(cell->cell()->col_index, index);
        EXPECT_EQ(cell->cell()->column.get(), column ? element(column) : nullptr);
        EXPECT_EQ(cell->cell()->column_group.get(), group ? element(group) : nullptr);
    };
    check("second", 1, "first", "group");
    check("third", 2, "last", "group");
    check("fourth", 3, nullptr, "empty");
    ASSERT_TRUE(element("first")->set_attribute("span", "1"));
    ASSERT_TRUE(element("table")->set_attribute("style", "width:200px;table-layout:fixed;border-collapse:separate"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    check("second", 1, "last", "group");
    check("third", 2, nullptr, "empty");
    check("fourth", 3, nullptr, "empty");
}

TEST_F(DynamicLayoutTest, FlexAndGridKeepTiedOrderAcrossContentsAndMutation) {
    load("<!doctype html><style>body{margin:0}#parent{display:flex;width:120px;grid-template-columns:repeat(3,40px)}"
         "#parent b{display:block;width:40px;height:24px;order:-2}#parent #late{order:3}"
         "#parent input{position:absolute;top:5px;height:80px}span{display:contents}</style>"
         "<div id='parent'><b id='late'></b><span><b id='a'></b><input><b id='b'></b></span></div>");
    auto check_order = [&]() {
        EXPECT_FLOAT_EQ(element("parent")->height, 24.0f);
        EXPECT_FLOAT_EQ(element("a")->x, 0.0f);
        EXPECT_FLOAT_EQ(element("b")->x, 40.0f);
        EXPECT_FLOAT_EQ(element("late")->x, 80.0f);
    };
    check_order();
    ASSERT_TRUE(element("parent")->set_attribute("style", "display:grid"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    check_order();
    ASSERT_TRUE(element("late")->set_attribute("style", "order:-2"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    EXPECT_FLOAT_EQ(element("late")->x, 0.0f);
    EXPECT_FLOAT_EQ(element("a")->x, 40.0f);
    EXPECT_FLOAT_EQ(element("b")->x, 80.0f);
}

TEST_F(DynamicLayoutTest, ScalarControlMeasurementsPreservePublishedDescendants) {
    load("<!doctype html><select id='select' size='4'><optgroup label='Letters'>"
         "<option>A</option><option id='option' selected>Wide label</option></optgroup></select>"
         "<svg id='svg' width='80' height='40'><foreignObject width='60' height='25'>"
         "<div id='text'>hello</div></foreignObject></svg>");
    LayoutContext context = {};
    layout_init(&context, document, &ui);
    auto check = [&](const char* id, const char* child_id, bool control) {
        SCOPED_TRACE(id);
        auto* block = lam::view_require_block(element(id));
        auto* child = element(child_id);
        ASSERT_NE(child, nullptr);
        float x = child->x, y = child->y, width = child->width, height = child->height;
        float used = block->height;
        EXPECT_GT(height, 0.0f);
        for (float available : {160.0f, 80.0f, 160.0f}) {
            AvailableSpace space = AvailableSpace::make_width_definite(available);
            IntrinsicSize size = control ? layout_measure_form_control(&context, block, space)
                                         : layout_measure_replaced(&context, block, space);
            EXPECT_GT(size.max_width, 0.0f);
            EXPECT_EQ(block->height, used);
            EXPECT_EQ(child->x, x);
            EXPECT_EQ(child->y, y);
            EXPECT_EQ(child->width, width);
            EXPECT_EQ(child->height, height);
        }
    };
    check("select", "option", true);
    check("svg", "text", false);
    layout_cleanup(&context);
}

TEST_F(DynamicLayoutTest, EmptyTableCellDoesNotRaiseTextBaselineToSpecifiedHeight) {
    load("<!doctype html><style>table{border-collapse:collapse}tr{vertical-align:baseline}"
         "td{height:30px;border:1px solid}</style>"
         "<table><tr><td id='text'>ABCDE</td><td></td></tr></table>");
    ASSERT_NE(document, nullptr);
    ASSERT_NE(element("text")->first_child, nullptr);
    EXPECT_LT(element("text")->first_child->y, 5.0f);
}

TEST_F(DynamicLayoutTest, TableCellStaticPositionTracksMiddleAlignment) {
    load("<!doctype html><div id='cell' style='position:relative;display:table-cell;"
         "vertical-align:middle;width:100px;height:100px'>"
         "<div id='target' style='position:absolute;top:0;width:100px;height:100px'></div></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_FLOAT_EQ(element("target")->y, 0.0f);
    ASSERT_TRUE(element("target")->set_attribute("style",
        "position:absolute;top:auto;width:100px;height:100px"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, true);
    EXPECT_FLOAT_EQ(element("target")->y, 50.0f);
}

TEST_F(DynamicLayoutTest, InlineBoundsIncludeDecoratedEmptyInline) {
    load("<!doctype html><span id='parent'>First line"
         "<span id='child' style='border:5px solid;border-right:none'></span></span>");
    ASSERT_NE(document, nullptr);
    EXPECT_LE(element("parent")->y, element("child")->y);
    EXPECT_GE(element("parent")->y + element("parent")->height,
              element("child")->y + element("child")->height);
}

TEST_F(DynamicLayoutTest, InlineFragmentBoundsKeepTheOwnersBlockEdges) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "body{margin:0;font:20px/2 Ahem}div{width:40px}span,ruby{background:pink}b{font:inherit;"
         "padding-top:10px;padding-bottom:20px}#border{border-block:5px solid}</style>"
         "<div><span id=single>X<b>Y</b></span></div>"
         "<div><ruby id=split><b>X</b> <b>Y</b></ruby></div>"
         "<div><span id=border><b>X</b> <b>Y</b></span></div>"
         "<div style='width:60px'><span id=mixed>A<b>X</b><i style='border:3px solid'></i></span></div>");
    struct Box { const char* id; float top, height; };
    const Box boxes[] = {{"single", 10, 20}, {"split", 10, 60}, {"border", 5, 70}, {"mixed", 7, 26}};
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        for (const Box& box : boxes) {
            SCOPED_TRACE(box.id);
            DomElement* owner = element(box.id);
            ASSERT_NE(owner, nullptr);
            EXPECT_FLOAT_EQ(owner->y, box.top);
            EXPECT_FLOAT_EQ(owner->height, box.height);
        }
    }
}

TEST_F(DynamicLayoutTest, NegativeIndentDoesNotReappearAfterForcedBreak) {
    load("<!doctype html><body style='width:1px;font-size:12px'>"
         "<div id='box' style='float:left;height:24px;border:3px solid;text-indent:-36px'>"
         "<span style='display:inline-block;width:60px;height:12px'></span><br>"
         "<span style='display:inline-block;width:12px;height:12px'></span></div></body>");
    ASSERT_NE(document, nullptr);
    EXPECT_FLOAT_EQ(element("box")->width, 30.0f);
}

TEST_F(DynamicLayoutTest, PreservedNewlinesIndentOnlyTheFirstIntrinsicLine) {
    load("<!doctype html><style>@font-face{font-family:Ahem;src:url('../test/layout/data/font/Ahem.ttf')}"
         "pre{float:left;clear:left;font:12px Ahem;border:3px solid;text-indent:-3em}"
         "i{display:inline-block;width:5em;height:1em}b{display:inline-block;width:1em;height:1em}"
         "</style><div style='width:1px'><pre id=min><i></i>\n<b></b></pre></div>"
         "<pre id=pref><i></i>\n<b></b></pre><pre id=last><b></b>\n<i></i></pre>"
         "<pre id=text>XXXXX\nX</pre><pre id=middle>XXXXX\nXXXX\nX</pre>");
    ASSERT_NE(document, nullptr);
    // the 60px first line contributes 24px, subsequent lines contribute their full width.
    EXPECT_FLOAT_EQ(element("min")->width, 30.0f);
    EXPECT_FLOAT_EQ(element("pref")->width, 30.0f);
    EXPECT_FLOAT_EQ(element("last")->width, 66.0f);
    EXPECT_FLOAT_EQ(element("text")->width, 30.0f);
    EXPECT_FLOAT_EQ(element("middle")->width, 54.0f);
}

TEST_F(DynamicLayoutTest, SplitInlineAncestorsIncludeDecoratedContinuations) {
    load("<!doctype html><style>body{margin:0;font:16px Times}b{display:block}</style>"
         "<div><span id=outer>First<span id=inner style='border:5px solid'>"
         "<b>Second</b></span>Third</span></div>"
         "<div><span id=plain>First<b>Second</b>Third</span></div>"
         "<div><span>First<span id=empty style='border-block:5px solid'>"
         "<b id=middle>Second</b></span>Third</span></div>"
         "<div><span id=wrapper>First<span style='padding:3px 6px 7px'>"
         "<b>Second</b></span>Third</span></div>");
    ASSERT_NE(document, nullptr);
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        EXPECT_FLOAT_EQ(element("outer")->y, element("inner")->y);
        EXPECT_FLOAT_EQ(element("outer")->height, element("inner")->height);
        EXPECT_FLOAT_EQ(element("outer")->height, element("plain")->height + 10.0f);
        EXPECT_FLOAT_EQ(element("empty")->height, element("middle")->height);
        EXPECT_FLOAT_EQ(element("wrapper")->height, element("plain")->height + 10.0f);
    }
}

TEST_F(DynamicLayoutTest, GridFlexTableMeasuresSeparatedRowGapsBeforeStretch) {
    load("<!doctype html><style>*{box-sizing:border-box}section{display:grid;grid-template-columns:300px}"
         "div{display:flex;padding:8px;border-spacing:2px 5px}"
         "table{flex:0 0 113px;border:2px solid;border-spacing:11px 6px}"
         "td{height:22px;border:1px solid}</style><section>"
         "<div id=one><table id=single><tr><td>one</td></tr></table></div>"
         "<div id=two><table id=multiple style='border-spacing:inherit'>"
         "<tr><td>one</td></tr><tr><td>two</td></tr></table></div>"
         "<div style='align-items:flex-start'><table id=start><tr><td>one</td></tr></table></div>"
         "<div><table id=tall><tr><td style='line-height:30px'>tall</td></tr></table></div>"
         "</section>");
    ASSERT_NE(document, nullptr);
    auto check_sizes = [&]() {
        EXPECT_FLOAT_EQ(element("single")->height, 38.0f);
        EXPECT_FLOAT_EQ(element("one")->height, 54.0f);
        EXPECT_FLOAT_EQ(element("multiple")->height, 63.0f);
        EXPECT_FLOAT_EQ(element("two")->height, 79.0f);
        EXPECT_FLOAT_EQ(element("start")->height, 38.0f);
        // 30px line plus the cell's UA padding, cell borders, row gaps and table borders.
        EXPECT_FLOAT_EQ(element("tall")->height, 50.0f);
    };
    // check the initial assignment before a warm table can supply cached properties.
    check_sizes();
    for (bool retained : {false, true}) {
        layout_html_doc(&ui, document, retained);
        check_sizes();
    }
}

TEST_F(DynamicLayoutTest, WhitespaceBetweenImageAndSvgIsPreserved) {
    load("<!doctype html><div style='font:16px Arial'>"
         "<img id='image' alt='Red box' style='width:80px;height:60px;display:inline-block'>\n "
         "<svg id='svg' style='width:80px;height:60px;display:inline-block;vertical-align:top' "
         "viewBox='0 0 80 60'><rect width='80' height='60'/></svg></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_GT(element("svg")->x - element("image")->x - element("image")->width, 1.0f);
}

TEST_F(DynamicLayoutTest, GridMaxContentTracksKeepFractionalWidth) {
    load("<!doctype html><div style='display:grid;width:400px;grid-template-columns:min-content max-content 1fr;gap:10px;font:14px Arial'>"
         "<div style='padding:10px;white-space:nowrap'>Min Content</div>"
         "<div id='content' style='padding:10px'>Maximum Content Width</div><div>Flexible</div></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_LT(element("content")->height, 40.0f);
}

TEST_F(DynamicLayoutTest, TableCellPercentagesDoNotGrowFirstPassRows) {
    load("<!doctype html><div style='display:flex;flex-direction:column'>"
         "<table id='table' style='border-spacing:0;width:100px;height:100px;flex:none'>"
         "<thead><tr style='height:50px'><td style='height:100%'></td></tr></thead>"
         "<tbody><tr style='height:50px'><td style='height:100%'></td></tr></tbody></table></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_FLOAT_EQ(element("table")->height, 100.0f);
}

TEST_F(DynamicLayoutTest, DefaultEmojiUsesColorFontLineMetrics) {
    load("<!doctype html><div style='font:16px Arial'>"
         "<span id='face' style='display:inline-block;padding:5px 10px'>😀</span>"
         "\n <span style='display:inline-block;padding:5px 10px'>❤️</span>"
         "\n <span id='star' style='display:inline-block;padding:5px 10px'>⭐</span>"
         "\n <span style='display:inline-block;padding:5px 10px'>🔥</span></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_FLOAT_EQ(element("star")->height, element("face")->height);
}

TEST_F(DynamicLayoutTest, BidiKeepsVisibleInteriorSpace) {
    load("<!doctype html><div style='font:32px/1 monospace'>"
         "<span dir='ltr'>x <span id='rtl' dir='rtl'> x </span> x</span></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_GT(element("rtl")->width, 30.0f);
}

TEST_F(DynamicLayoutTest, AutoWidthColumnsBalanceParagraphLines) {
    load("<!doctype html><div id='columns' style='width:1104px;column-width:200px;column-gap:25px;font:16px/1.6 Arial'>"
         "<p>This container will create as many columns as can fit based on the column-width setting. The actual number depends on the container width.</p>"
         "<p>Lorem ipsum dolor sit amet, consectetur adipiscing elit. Sed do eiusmod tempor incididunt ut labore et dolore magna aliqua.</p>"
         "<p>Ut enim ad minim veniam, quis nostrud exercitation ullamco laboris.</p></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_NEAR(element("columns")->height, 92.8f, 1.0f);
}

TEST_F(DynamicLayoutTest, EmojiMetricsSurviveEarlierSymbolFallbacks) {
    char* source = read_text_file("test/layout/data/baseline/issue_unicode_width_001.html");
    ASSERT_NE(source, nullptr);
    load(source);
    free(source);
    ASSERT_NE(document, nullptr);
    DomNode* body = document->root->last_child;
    while (body && !body->is_element()) body = body->prev_sibling;
    ASSERT_NE(body, nullptr);
    DomNode* row = body->as_element()->last_child;
    while (row && !row->is_element()) row = row->prev_sibling;
    ASSERT_NE(row, nullptr);
    float emoji_height = 0.0f;
    for (DomNode* child = row->as_element()->first_child; child; child = child->next_sibling) {
        if (!child->is_element()) continue;
        if (emoji_height == 0.0f) emoji_height = child->height;
        EXPECT_FLOAT_EQ(child->height, emoji_height);
    }
}

TEST_F(DynamicLayoutTest, ReversedCounterIncludesFollowingSiblingScope) {
    load("<!doctype html><style>ol{counter-reset:reversed(foo)}"
         "li{counter-increment:foo -2}li::before{content:counters(foo,'.')}</style>"
         "<ol></ol><div><li id='first'></li><li></li><li id='last'></li></div>"
         "<div style='counter-reset:other'></div>"
         "<ol></ol><div><li id='again'></li><li></li><li></li></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_STREQ(element("first")->pseudo_prop()->before->first_child->as_text()->text, "6");
    EXPECT_STREQ(element("last")->pseudo_prop()->before->first_child->as_text()->text, "2");
    EXPECT_STREQ(element("again")->pseudo_prop()->before->first_child->as_text()->text, "6");
}

TEST_F(DynamicLayoutTest, ClearanceUsesFloatMarginBottom) {
    load("<!doctype html><body style='margin:0'><div style='height:164px'></div>"
         "<hr style='margin:0 0 24px'>"
         "<div style='float:left;width:100px;height:46px;margin-bottom:10px'></div>"
         "<hr id='clear' style='clear:both;margin:64px 0 24px'></body>");
    ASSERT_NE(document, nullptr);
    EXPECT_FLOAT_EQ(element("clear")->y, 246.0f);
}

TEST_F(DynamicLayoutTest, BalancedColumnsIncludeAdjoiningParagraphMargins) {
    load("<!doctype html><div id='columns' style='width:1104px;column-count:3;column-gap:30px;font:16px/1.6 Arial'>"
         "<p>Lorem ipsum dolor sit amet, consectetur adipiscing elit.</p>"
         "<p>Sed do eiusmod tempor incididunt ut labore et dolore.</p>"
         "<p>Ut enim ad minim veniam, quis nostrud exercitation.</p></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_NEAR(element("columns")->height, 72.53f, 1.0f);
}

TEST_F(DynamicLayoutTest, DeferredPercentagesUpdateOnlyWinningFlowMargins) {
    load("<!doctype html><style>"
         "#frame{display:flow-root;width:100px;padding:1px}"
         ".card{margin-block-end:25%}#card{margin-top:10%;margin-bottom:7px;height:10px}"
         "</style><div id='frame'><div id='card' class='card'></div></div>");
    ViewBlock* card = lam::view_as_block(element("card"));
    ASSERT_NE(card, nullptr);
    ASSERT_TRUE(card->boundary()->has_flow_margin);

    layout_reresolve_percentage_margins(card, 200.0f, nullptr);
    ResolvedMarginSide top = view_boundary_flow_margin(card->boundary(), CSS_BOX_SIDE_TOP);
    EXPECT_FLOAT_EQ(top.value, 20.0f);
    EXPECT_EQ(top.type, CSS_VALUE__PERCENTAGE);
    EXPECT_FLOAT_EQ(view_boundary_flow_margin(card->boundary(), CSS_BOX_SIDE_BOTTOM).value, 7.0f);
}

TEST_F(DynamicLayoutTest, ReversedCounterIncludesOwnIncrement) {
    load("<!doctype html><style>span{counter-increment:part -2}"
         "#reset{counter-reset:reversed(part)}#result::before{content:counter(part)}</style>"
         "<div><span id='reset'></span><span></span><span id='result'></span>"
         "<span></span><span></span><span></span><span></span></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_STREQ(element("result")->pseudo_prop()->before->first_child->as_text()->text, "10");
}

TEST_F(DynamicLayoutTest, FlexFreezesEveryConstrainedItemBeforeSharingTheRemainder) {
    StrBuf* source = strbuf_create("<!doctype html><style>section{display:flex}"
        "div{flex:1 1 0px;min-width:0;height:1px}</style>");
    for (bool wide : {true, false}) {
        float width = wide ? 8192.0f : 1024.0f;
        strbuf_append_format(source, "<section style='width:%gpx'>", width);
        // each leading item requests 3/4 of the remaining space but can take only half.
        for (int step = 9; step >= 0; --step) {
            width *= 0.5f;
            strbuf_append_format(source, "<div style='flex-grow:%d;max-width:%gpx'></div>",
                                 6 << (2 * step), width);
        }
        strbuf_append_format(source, "<div id='%s'></div><div></div></section>",
                             wide ? "wide" : "narrow");
    }
    load(source->str);
    strbuf_free(source);
    ASSERT_NE(document, nullptr);
    EXPECT_FLOAT_EQ(element("wide")->width, 4.0f);
    EXPECT_FLOAT_EQ(element("narrow")->width, 0.5f);
}

TEST_F(DynamicLayoutTest, FlexSvgAutomaticCrossSizeUsesFlexedMainSize) {
    load("<!doctype html><style>body{margin:0}.page{display:flex;flex-direction:column}"
         ".bar{display:flex;align-items:center;padding:8px}.icon{width:14px}"
         "#logical{inline-size:14px}#padded{padding:2px;border:1px solid}"
         "#fixed{height:9px}</style><div class='page'>"
         "<a id='bar' class='bar'><span>Announcement</span>"
         "<svg id='physical' class='icon' viewBox='0 0 20 20'></svg>"
         "<svg id='logical' class='icon' viewBox='0 0 20 10'></svg>"
         "<svg id='padded' class='icon' viewBox='0 0 20 20'></svg>"
         "<svg id='fixed' class='icon' viewBox='0 0 20 20'></svg></a>"
         "<main id='hero'>Hero heading</main></div>");
    for (int phase = 0; phase < 2; phase++) {
        SCOPED_TRACE(phase);
        if (phase) {
            ASSERT_TRUE(element("physical")->set_attribute("style", "width:28px"));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, false);
        }
        EXPECT_NEAR(element("physical")->width, phase ? 28.0f : 14.0f, 0.1f);
        EXPECT_NEAR(element("physical")->height, phase ? 28.0f : 14.0f, 0.1f);
        EXPECT_NEAR(element("logical")->width, 14.0f, 0.1f);
        EXPECT_NEAR(element("logical")->height, 7.0f, 0.1f);
        EXPECT_NEAR(element("padded")->width, 20.0f, 0.1f);
        EXPECT_NEAR(element("padded")->height, 20.0f, 0.1f);
        EXPECT_NEAR(element("fixed")->height, 9.0f, 0.1f);
        EXPECT_NEAR(element("bar")->height, phase ? 44.0f : 36.0f, 0.1f);
        EXPECT_NEAR(element("hero")->y, element("bar")->height, 0.1f);
    }
}

TEST_F(DynamicLayoutTest, PositionedIntrinsicLimitsUseCyclicCanvasContributions) {
    const char* keywords[] = {"min-content", "fit-content", "max-content"};
    StrBuf* source = strbuf_create("<!doctype html><style>body{margin:0}"
        ".cb{position:relative;width:100px;height:100px}"
        ".test{position:absolute;inset:0;margin:5px;border:3px solid;padding:2px}"
        "canvas{display:block;width:100%}</style>");
    for (bool minimum_limit : {true, false}) {
        for (int index = 0; index < 3; index++) {
            strbuf_append_format(source,
                "<div class='cb'><div id='%s%d' class='test' style='width:%s;%s-width:%s'>"
                "<canvas width='20' height='10'></canvas></div></div>",
                minimum_limit ? "min" : "max", index, minimum_limit ? "0" : "500px",
                minimum_limit ? "min" : "max", keywords[index]);
        }
    }
    load(source->str);
    strbuf_free(source);
    ASSERT_NE(document, nullptr);
    for (bool minimum_limit : {true, false}) {
        for (int index = 0; index < 3; index++) {
            char id[16];
            snprintf(id, sizeof(id), "%s%d", minimum_limit ? "min" : "max", index);
            SCOPED_TRACE(id);
            DomElement* box = element(id);
            ASSERT_NE(box, nullptr);
            DomNode* canvas = box->first_child;
            ASSERT_NE(canvas, nullptr);
            bool min_content = index == 0;
            EXPECT_NEAR(box->width, min_content ? 10.0f : 30.0f, 0.1f);
            EXPECT_NEAR(canvas->width, min_content ? 0.0f : 20.0f, 0.1f);
            EXPECT_NEAR(canvas->height, min_content ? 0.0f : 10.0f, 0.1f);
        }
    }
}

TEST_F(DynamicLayoutTest, FlexSvgDimensionHintsPreserveIndependentCrossSize) {
    load("<!doctype html><style>body{margin:0}.row{display:flex;width:600px}"
         ".tall{height:80px}.column{display:flex;flex-direction:column;height:200px}"
         "svg{flex:none}</style><div class='row'><span class='tall'></span>"
         "<svg id='natural' width='40' height='40' viewBox='0 0 4 1'></svg>"
         "<svg id='automatic' width='40' height='40' viewBox='0 0 4 1' style='height:auto;align-self:flex-start'></svg>"
         "</div><div class='column'>"
         "<svg id='column' width='40' height='40' viewBox='0 0 4 1'></svg></div>");
    ASSERT_NE(document, nullptr);
    for (int phase = 0; phase < 2; phase++) {
        SCOPED_TRACE(phase);
        if (phase) {
            ASSERT_TRUE(element("natural")->set_attribute("height", "60"));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, false);
        }
        EXPECT_NEAR(element("natural")->width, 40.0f, 0.1f);
        EXPECT_NEAR(element("natural")->height, phase ? 60.0f : 40.0f, 0.1f);
        EXPECT_NEAR(element("automatic")->height, 10.0f, 0.1f);
        EXPECT_NEAR(element("column")->width, 40.0f, 0.1f);
        EXPECT_NEAR(element("column")->height, 40.0f, 0.1f);
    }
}

TEST_F(DynamicLayoutTest, InlineAtomicAlignmentPreservesRelativeAncestors) {
    load("<!doctype html><style>body{margin:0}section{font-size:0;line-height:0;width:600px;height:400px}"
         "span{position:relative;left:40px;top:40px}#inner{left:10px;top:10px}"
         "#marker{display:inline-block;vertical-align:top;width:100px;height:100px;background:lime}"
         "</style><section><span><span id='inner'><i id='marker'></i></span></span></section>");
    const char* styles[] = {"", "position:relative;left:5px;top:5px", "", "position:relative;left:5px;top:5px"};
    for (int index = 0; index < 4; index++) {
        SCOPED_TRACE(index);
        ASSERT_TRUE(element("marker")->set_attribute("style", styles[index]));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        float offset = index % 2 ? 55.0f : 50.0f;
        EXPECT_NEAR(element("marker")->x, offset, 0.01f);
        EXPECT_NEAR(element("marker")->y, offset, 0.01f);
    }
}

TEST_F(DynamicLayoutTest, ZeroPositionedSiblingsSharePaintAndHitOrder) {
    load("<!doctype html><style>body{margin:0}#hero{position:relative;width:600px;height:400px}"
         "#background{position:absolute;inset:0;background:navy}"
         "#foreground{position:relative;left:40px;top:40px;width:100px;height:100px;background:lime}"
         "</style><section id='hero'><div id='background'></div><div id='foreground'></div></section>");
    const char* backgrounds[] = {"", "z-index:0", "z-index:1", "z-index:-1"};
    for (int index = 0; index < 4; index++) {
        SCOPED_TRACE(backgrounds[index]);
        ASSERT_TRUE(element("background")->set_attribute("style", backgrounds[index]));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        render_html_doc(&ui, document->view_tree, "temp/ledger-positioned-order.png");
        ASSERT_FALSE(ui.render_failed);
        int width, height, channels;
        unsigned char* pixels = image_load("temp/ledger-positioned-order.png", &width, &height, &channels, 4);
        ASSERT_NE(pixels, nullptr);
        ASSERT_GT(width, 60); ASSERT_GT(height, 60);
        const unsigned char* pixel = pixels + (60 * width + 60) * 4;
        EXPECT_EQ(pixel[0], 0);
        EXPECT_EQ(pixel[1], index == 2 ? 0 : 255);
        EXPECT_EQ(pixel[2], index == 2 ? 128 : 0);
        image_free(pixels);
        EXPECT_EQ(hit_at(60.0f,60.0f), element(index == 2 ? "background" : "foreground"));
    }
}

TEST_F(DynamicLayoutTest, PositionedSvgHitEntersForeignObjectOnce) {
    load("<!doctype html><style>html,body{margin:0}svg{position:absolute;left:0;top:0}</style>"
         "<svg width='240' height='120'><foreignObject x='10' y='10' width='120' height='80'>"
         "<div id='inside' xmlns='http://www.w3.org/1999/xhtml' "
         "style='position:relative;width:100%;height:100%;background:red'></div></foreignObject></svg>");
    ASSERT_NE(element("inside"), nullptr);
    EXPECT_EQ(hit_at(40.0f, 40.0f), element("inside"));
}

TEST_F(DynamicLayoutTest, UnorderedLayersKeepProjectedTreeOrderForEqualKeys) {
    load("<!doctype html><style>body{margin:0}i{position:absolute;left:0;top:0;width:80px;"
         "height:80px;background:red}</style><i style='z-index:9'></i><i style='z-index:2'></i>"
         "<section><article><i id='top' style='z-index:9;background:blue'></i></article></section>"
         "<i style='z-index:7'></i><i style='z-index:-2'></i>");
    RenderOutputTarget target = {};
    render_output_target_init(&target, RENDER_OUTPUT_SCREEN, nullptr);
    ASSERT_EQ(render_output_render_view_tree_to_target(&ui, document->view_tree, &target), 0);
    test_radiant_expect_surface_pixel(ui.surface, 40, 40, 0, 0, 255);
    EXPECT_EQ(hit_at(40.0f, 40.0f), element("top"));
}

TEST_F(DynamicLayoutTest, StringListMarkersPaintAndRefreshAfterStyleChanges) {
    load("<!doctype html><style>html,body{margin:0;background:white}"
         "ul{margin:0;padding-left:60px;font-size:32px}li{height:50px}"
         "</style><ul id='list' style=\"list-style-type:'– '\">"
         "<li id='item'></li></ul>");
    const char* styles[] = {"list-style-type:'– '", "list-style-type:'∗ '",
                            "list-style-type:'· '", "list-style-type:none"};
    for (int phase = 0; phase < 4; phase++) {
        SCOPED_TRACE(phase);
        ASSERT_TRUE(element("list")->set_attribute("style", styles[phase]));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        render_html_doc(&ui, document->view_tree, "temp/string-list-marker.png");
        ASSERT_FALSE(ui.render_failed);
        int width, height, channels;
        unsigned char* pixels = image_load("temp/string-list-marker.png", &width, &height, &channels, 4);
        ASSERT_NE(pixels, nullptr);
        ASSERT_GT(width, 60); ASSERT_GT(height, 50);
        bool painted = false;
        for (int y = 0; y < 50; y++) {
            for (int x = 0; x < 60; x++) {
                const unsigned char* pixel = pixels + (y * width + x) * 4;
                if (pixel[0] < 240 || pixel[1] < 240 || pixel[2] < 240) painted = true;
            }
        }
        EXPECT_EQ(painted, phase != 3);
        image_free(pixels);
    }
}

TEST_F(DynamicLayoutTest, PropagatedBodyBackgroundPrecedesNegativeStackingLayers) {
    const char* backgrounds[] = {"body{background:white}",
        "body{background:linear-gradient(white,blue)}", "html{background:lime}body{background:white}"};
    for (int phase = 0; phase < 3; phase++) {
        SCOPED_TRACE(phase);
        if (document) { free_document(document); document = nullptr; ui.document = nullptr; }
        StrBuf* source = strbuf_create("<!doctype html><style>html,body{margin:0}");
        strbuf_append_str(source, backgrounds[phase]);
        strbuf_append_str(source, ".hero{position:relative;height:800px}"
            ".sky{position:absolute;inset:0 auto 0 0;width:100px;z-index:-1;background:red}</style>"
            "<div class='hero'><div class='sky'></div>Heading</div>");
        load(source->str);
        strbuf_free(source);
        render_html_doc(&ui, document->view_tree, "temp/ledger-canvas-order.png");
        ASSERT_FALSE(ui.render_failed);
        int width, height, channels;
        unsigned char* pixels = image_load("temp/ledger-canvas-order.png", &width, &height, &channels, 4);
        ASSERT_NE(pixels, nullptr);
        ASSERT_GT(width, 100); ASSERT_GT(height, 100);
        const unsigned char* pixel = pixels + (100 * width + 50) * 4;
        EXPECT_EQ(pixel[0], 255);
        EXPECT_EQ(pixel[1], phase == 2 ? 255 : 0);
        EXPECT_EQ(pixel[2], phase == 2 ? 255 : 0);
        const unsigned char* canvas = pixels + (100 * width + 200) * 4;
        EXPECT_EQ(canvas[2], 255);
        if (phase == 1) EXPECT_LT(canvas[0], 250);
        else EXPECT_EQ(canvas[0], 255);
        image_free(pixels);
    }
}

TEST_F(DynamicLayoutTest, PositionedIntrinsicSizingDoesNotLeakIntoFollowingBlocks) {
    load("<!doctype html><style>body{margin:0}header{position:fixed;width:max-content}"
         "</style><header id='navigation'>Navigation</header>"
         "<main id='flow'><div style='width:3000px;height:20px'>Wide content</div></main>"
         "<div id='next'>Following sibling</div>");
    const char* styles[] = {"position:fixed;width:max-content", "position:absolute;width:min-content",
        "position:fixed;width:140px"};
    for (const char* style : styles) {
        SCOPED_TRACE(style);
        ASSERT_TRUE(element("navigation")->set_attribute("style", style));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        EXPECT_NEAR(element("flow")->width, 1200.0f, 0.1f);
        EXPECT_NEAR(element("next")->width, 1200.0f, 0.1f);
        EXPECT_NEAR(element("flow")->first_child->width, 3000.0f, 0.1f);
    }
}

TEST_F(DynamicLayoutTest, NestedColumnIntrinsicHeightIncludesMainAxisGaps) {
    load("<!doctype html><style>html{height:100%}body{margin:0;display:flex;"
         "flex-direction:column;min-height:100vh}main,.page{display:flex;"
         "flex-direction:column;flex-grow:1}.page{gap:120px;padding:20px}"
         ".hero{display:flex;flex-direction:column;height:92vh;min-height:540px;max-height:1100px}"
         ".section{height:100%;display:flex;flex-direction:column;flex-grow:1;overflow:hidden}"
         ".picture{height:100%;min-height:600px}.rest{height:6000px}</style>"
         "<div><main id='main'><div id='page' class='page'><div id='hero' class='hero'>"
         "<section class='section'><div class='picture'>Hero</div></section></div>"
         "<div id='rest' class='rest'>Rest</div></div></main><footer style='height:400px'>Footer</footer></div>");
    for (float gap : {120.0f, 40.0f}) {
        if (gap == 40.0f) {
            ASSERT_TRUE(element("page")->set_attribute("style", "gap:40px"));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, false);
        }
        EXPECT_NEAR(element("hero")->height, 736.0f, 0.1f);
        EXPECT_NEAR(element("rest")->height, 6000.0f, 0.1f);
        EXPECT_NEAR(element("page")->height, 40.0f + 736.0f + gap + 6000.0f, 0.1f);
        EXPECT_NEAR(element("main")->height, element("page")->height, 0.1f);
    }
}

TEST_F(DynamicLayoutTest, UnknownCustomLayoutNamesKeepOrderedGeneratedEffects) {
    load("<!doctype html><style>a::before{content:'A'}</style>"
         "<a>Label</a><section data-radiant-layout='unit-effect-probe'></section>");
    LayoutContext context = {};
    layout_init(&context, document, &ui);
    ASSERT_TRUE(layout_prepare_generated_effects(&context, document->root));
    EXPECT_TRUE(context.generated_effects_prepared);
    ASSERT_TRUE(custom_layout_register("unit-effect-probe",
        [](const CustomLayoutContext*, CustomLayoutResult*) -> bool { return false; }));
    context.generated_effects_prepared = false;
    EXPECT_TRUE(layout_prepare_generated_effects(&context, document->root));
    EXPECT_FALSE(context.generated_effects_prepared);
    custom_layout_registry_clear();
    layout_cleanup(&context);
}

TEST_F(DynamicLayoutTest, GeneratedStyleRefreshLeavesAuthoredHostInputsUnchanged) {
    load("<!doctype html><style>ul{display:flex;flex-wrap:wrap;align-items:center}"
         "a{position:relative}a::before{content:'';position:absolute;width:6px;height:6px}"
         "#other::before{background:red}</style><ul><li id='item'><a id='link'>What</a></li>"
         "<li><a id='other'>Why</a></li></ul><section data-layout='grid'></section>");
    DomElement* item = element("item");
    DomElement* link = element("link");
    ASSERT_NE(link->pseudo_prop(), nullptr);
    DomElement* pseudo = link->pseudo_prop()->before;
    ASSERT_NE(pseudo, nullptr);
    uint32_t revision = item->intrinsic_input_revision;
    StyleTree* original = link->pseudo_style(PSEUDO_STYLE_BEFORE);
    StyleTree* replacement = element("other")->pseudo_style(PSEUDO_STYLE_BEFORE);
    ASSERT_NE(original, nullptr);
    ASSERT_NE(replacement, nullptr);
    for (StyleTree* style : {original, replacement, original}) {
        uint32_t pseudo_revision = pseudo->intrinsic_input_revision;
        dom_element_borrow_specified_style(pseudo, style);
        EXPECT_EQ(item->intrinsic_input_revision, revision);
        EXPECT_GT(pseudo->intrinsic_input_revision, pseudo_revision);
        EXPECT_TRUE(pseudo->needs_style_recompute());
        EXPECT_FALSE(pseudo->styles_resolved());
    }
    ASSERT_TRUE(link->set_attribute("style", "font-size:24px"));
    EXPECT_NE(item->intrinsic_input_revision, revision);
}

TEST_F(DynamicLayoutTest, UniversalPseudoResetSharesStylesUntilOverridden) {
    load("<!doctype html><style id='reset'>*::before,::after{box-sizing:border-box!important}</style>"
         "<style>.generated::before{box-sizing:content-box;content:'label';display:block}</style>"
         "<div id='plain'></div><div id='other'></div><div id='host' class='generated'></div>");
    DomElement* plain = element("plain");
    DomElement* other = element("other");
    DomElement* host = element("host");
    ASSERT_TRUE(plain && other && host);
    StyleTree* shared = plain->pseudo_style(PSEUDO_STYLE_BEFORE);
    ASSERT_NE(shared, nullptr);
    EXPECT_EQ(other->pseudo_style(PSEUDO_STYLE_BEFORE), shared);
    EXPECT_FALSE(plain->ext);
    EXPECT_FALSE(plain->rare_ext);
    EXPECT_FALSE(other->pseudo_prop());
    ASSERT_NE(host->pseudo_prop(), nullptr);
    ASSERT_NE(host->pseudo_prop()->before, nullptr);
    EXPECT_NE(host->pseudo_style(PSEUDO_STYLE_BEFORE), shared);
    EXPECT_EQ(host->pseudo_prop()->before->specified_style, host->pseudo_style(PSEUDO_STYLE_BEFORE));

    char value[32];
    for (DomElement* node : {plain, host}) {
        ASSERT_TRUE(css_prop_serialize_computed(node, CSS_PROPERTY_BOX_SIZING,
            PSEUDO_ELEMENT_BEFORE, value, sizeof(value)));
        EXPECT_STREQ(value, "border-box");
    }
    ASSERT_TRUE(host->remove_attribute("class"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    EXPECT_EQ(host->pseudo_style(PSEUDO_STYLE_BEFORE), shared);
    EXPECT_FALSE(host->pseudo_style_group());

    CssStylesheet* reset = nullptr;
    for (int i = 0; i < document->stylesheet_count; i++) {
        if (document->stylesheets[i]->owner_element == element("reset"))
            reset = document->stylesheets[i];
    }
    ASSERT_NE(reset, nullptr);
    reset->disabled = true;
    radiant_recascade_document(document);
    EXPECT_EQ(plain->pseudo_style(PSEUDO_STYLE_BEFORE), nullptr);
    EXPECT_EQ(plain->pseudo_style(PSEUDO_STYLE_AFTER), nullptr);
    EXPECT_FALSE(plain->ext);
    ASSERT_TRUE(css_prop_serialize_computed(plain, CSS_PROPERTY_BOX_SIZING,
        PSEUDO_ELEMENT_BEFORE, value, sizeof(value)));
    EXPECT_STREQ(value, "content-box");
}

TEST_F(DynamicLayoutTest, NestedColumnIntrinsicHeightRetainsInlineForcedBreaks) {
    load("<!doctype html><style>body{margin:0;font:20px/24px monospace}"
         "*{box-sizing:border-box}#hero{display:flex;align-items:flex-end;width:600px;"
         "height:360px;padding:20px}#row{display:flex;align-items:flex-end;width:560px}"
         "#column,#group,#title{display:flex;flex-direction:column;flex:none;height:min-content}"
         "#column{width:240px;gap:40px}#group{width:240px;gap:24px}#wrap{display:contents}"
         "#spacer{height:42px;flex:none}#title{width:100%;margin:0 12px}h1{margin:0;font:30px/36px monospace}"
         "p{margin:0;font:12px/24px monospace}#button{width:80px;height:48px;flex:none}</style>"
         "<div id='hero'><div id='row'><div id='column'><div id='group'><div id='spacer'></div>"
         "<div id='wrap'><div id='title'><h1 id='heading'><span>AAAA AAAA AAAA AAAA</span>"
         "<span id='break'><br></span><span>BBBB</span></h1></div></div>"
         "<p>first line<br>second line</p></div><div id='button'></div></div></div></div>");
    // the first pass must size fixed-width descendants before later recascades materialize their styles.
    EXPECT_NEAR(element("column")->height, 334.0f, 0.1f);
    EXPECT_NEAR(element("column")->y, 0.0f, 0.1f);
    EXPECT_NEAR(element("title")->width, 240.0f, 0.1f);
    EXPECT_NEAR(element("button")->y + element("button")->height, 334.0f, 0.1f);
    struct Case { const char* alignment; const char* group_width; } cases[] = {
        {"stretch", "100%"}, {"flex-start", "240px"}, {"stretch", "100%"}
    };
    for (const Case& entry : cases) {
        SCOPED_TRACE(entry.alignment);
        StrBuf* style = strbuf_new();
        strbuf_append_format(style, "align-items:%s", entry.alignment);
        for (const char* id : {"column", "group", "title"})
            ASSERT_TRUE(element(id)->set_attribute("style", style->str));
        strbuf_append_format(style, ";width:%s", entry.group_width);
        ASSERT_TRUE(element("group")->set_attribute("style", style->str));
        strbuf_free(style);
        ASSERT_TRUE(element("row")->set_attribute("style", "height:min-content"));
        for (bool show_break : {true, false, true}) {
            SCOPED_TRACE(show_break);
            ASSERT_TRUE(element("break")->set_attribute("style", show_break ? "" : "display:none"));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, false);
            EXPECT_NEAR(element("heading")->height, show_break ? 108.0f : 72.0f, 0.1f);
            EXPECT_NEAR(element("column")->height, show_break ? 334.0f : 298.0f, 0.1f);
            EXPECT_NEAR(element("row")->height, element("column")->height, 0.1f);
            EXPECT_NEAR(element("column")->y, 0.0f, 0.1f);
            EXPECT_NEAR(element("button")->y + element("button")->height,
                        element("column")->height, 0.1f);
        }
    }
    DomNode* selected_text = element("heading")->first_child->as_element()->first_child;
    float x = selected_text->x, y = selected_text->y;
    float width = selected_text->width, height = selected_text->height;
    LayoutContext context = {};
    layout_init(&context, document, &ui);
    for (float query_width : {120.0f, 240.0f, 120.0f}) {
        EXPECT_NEAR(calculate_max_content_height(&context, element("heading"), query_width),
                    query_width == 120.0f ? 180.0f : 108.0f, 0.1f);
        EXPECT_FLOAT_EQ(selected_text->x, x);
        EXPECT_FLOAT_EQ(selected_text->y, y);
        EXPECT_FLOAT_EQ(selected_text->width, width);
        EXPECT_FLOAT_EQ(selected_text->height, height);
        EXPECT_NEAR(element("heading")->height, 108.0f, 0.1f);
    }
    layout_cleanup(&context);
}

TEST_F(DynamicLayoutTest, TextBreaksAndTransformsInheritIndependently) {
    load("<!doctype html><style>div{word-break:keep-all;text-transform:uppercase}"
         "span{display:contents;overflow-wrap:anywhere}b{line-break:strict;text-transform:unset}"
         "i{line-break:initial;overflow-wrap:normal;text-transform:none}</style>"
         "<div><span><b id='outer'>abc<i id='inner'>def</i></b></span></div>");
    LayoutContext context = {};
    LayoutPassScope pass(&context, document, &ui);
    DomNode* outer = element("outer")->first_child;
    DomNode* inner = element("inner")->first_child;
    LayoutTextBreakStyle inherited = layout_text_break_style(&context, outer);
    EXPECT_EQ(inherited.word_break, CSS_VALUE_KEEP_ALL);
    EXPECT_EQ(inherited.line_break, CSS_VALUE_STRICT);
    EXPECT_TRUE(inherited.anywhere());
    LayoutTextBreakStyle overridden = layout_text_break_style(&context, inner);
    EXPECT_EQ(overridden.word_break, CSS_VALUE_KEEP_ALL);
    EXPECT_EQ(overridden.line_break, CSS_VALUE_AUTO);
    EXPECT_FALSE(overridden.anywhere());
    for (auto source : {TextTransformSource::Declarations, TextTransformSource::UsedStyle}) {
        EXPECT_EQ(layout_text_transform(outer, source), CSS_VALUE_UPPERCASE);
        EXPECT_EQ(layout_text_transform(inner, source), CSS_VALUE_NONE);
    }
}

TEST_F(DynamicLayoutTest, CenteredAutoColumnMeasuresFlattenedTextItemsBeforeAlignment) {
    load("<!doctype html><style>body{margin:0}*{box-sizing:border-box}"
         "#hero{display:flex;flex-direction:column;align-items:center;justify-content:center;"
         "width:1200px;height:800px;padding-top:84px}#column{display:flex;flex-direction:column;"
         "align-items:center;justify-content:center;width:100%;height:min-content;gap:32px;"
         "padding-bottom:80px;overflow:clip}#wrap{display:contents}#title{display:flex;"
         "flex-direction:column;flex:none;width:100%;height:auto}h1{margin:0;font:48px/60px monospace}"
         "#button{display:flex;flex:none;width:100px;height:56px}</style>"
         "<div id='hero'><div id='column'><div id='wrap'><div id='title'>"
         "<h1 id='heading'>AAAA AAAA AAAA<br><span>BBBB BBBB BBBB</span></h1>"
         "</div></div><div id='button'></div></div></div>");
    for (const char* alignment : {"center", "flex-start", "center"}) {
        SCOPED_TRACE(alignment);
        StrBuf* style = strbuf_new();
        strbuf_append_format(style, "justify-content:%s", alignment);
        ASSERT_TRUE(element("column")->set_attribute("style", style->str));
        strbuf_free(style);
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        EXPECT_NEAR(element("heading")->height, 120.0f, 0.1f);
        EXPECT_NEAR(element("title")->y, 0.0f, 0.1f);
        EXPECT_NEAR(element("column")->height, 288.0f, 0.1f);
        EXPECT_NEAR(element("column")->y, 298.0f, 0.1f);
        EXPECT_NEAR(element("button")->y, 152.0f, 0.1f);
    }
}

TEST_F(DynamicLayoutTest, IntrinsicHeightResolvesWidthExpressionsAndLimits) {
    load("<!doctype html><style>body{margin:0}*{box-sizing:border-box}"
         "#outer{display:flex;flex-direction:column;width:600px;--size:200px}"
         "#card{width:100%;padding:20px}#narrow{width:200px;margin:auto}"
         "img{display:block;width:100%;height:auto;aspect-ratio:1}"
         "#band{height:10px;flex:none}</style><div id='outer'><div id='card'>"
         "<div id='narrow'><img id='image' src=\"data:image/svg+xml,%3Csvg "
         "xmlns='http://www.w3.org/2000/svg' width='200' height='200'/%3E\">"
         "</div></div><div id='band'></div></div>");
    const char* styles[] = {"width:200px", "width:var(--size)",
        "width:calc(100% - 360px)", "width:100%;max-width:200px",
        "width:100px;min-width:200px", "width:var(--size);--size:320px"};
    for (int index = 0; index < 6; index++) {
        SCOPED_TRACE(styles[index]);
        ASSERT_TRUE(element("narrow")->set_attribute("style", styles[index]));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        float size = index == 5 ? 320.0f : 200.0f;
        EXPECT_NEAR(element("narrow")->width, size, 0.02f);
        EXPECT_NEAR(element("image")->height, size, 0.02f);
        EXPECT_NEAR(element("card")->height, size + 40.0f, 0.02f);
        EXPECT_NEAR(element("band")->y, size + 40.0f, 0.02f);
    }
    LayoutContext context = {};
    layout_init(&context, document, &ui);
    {
        LayoutContainingBlockScope parent_scope(&context, LAYOUT_AXIS_X, 560.0f);
        for (bool used_width : {false, true, false, true}) {
            EXPECT_NEAR(calculate_max_content_height(&context, element("narrow"),
                560.0f, false, used_width), used_width ? 560.0f : 320.0f, 0.02f);
            EXPECT_NEAR(element("narrow")->width, 320.0f, 0.02f);
            EXPECT_NEAR(element("image")->height, 320.0f, 0.02f);
        }
    }
    layout_cleanup(&context);
}

TEST_F(DynamicLayoutTest, GridRowHeightUsesTheSolvedPercentageWidth) {
    load("<!doctype html><style>body{margin:0}*{box-sizing:border-box}"
         "#section{width:600px;display:flex;align-items:center;min-height:400px}"
         "#wrapper{width:100%}#grid{display:grid;width:100%;"
         "grid-template-columns:1fr 1fr 1fr;gap:16px}"
         "#center{min-width:280px;height:200px}#left,#right{width:100%;overflow:hidden}"
         "img{display:block;width:100%;height:auto;aspect-ratio:1;object-fit:contain}</style>"
         "<div id='section'><div id='wrapper'><div id='grid'><div id='left'></div>"
         "<div id='center'></div><div id='right'><img id='image' "
         "src=\"data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='200'/%3E\">"
         "</div></div></div></div>");
    for (float width : {600.0f, 900.0f, 600.0f}) {
        const char* style = width == 900.0f ? "width:900px" : "width:600px";
        ASSERT_TRUE(element("section")->set_attribute("style", style));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        float side = width == 600.0f ? 144.0f : (900.0f - 32.0f) / 3.0f;
        float row = max(200.0f, side);
        EXPECT_NEAR(element("section")->height, 400.0f, 0.02f);
        EXPECT_NEAR(element("grid")->height, row, 0.02f);
        EXPECT_NEAR(element("wrapper")->y, (400.0f - row) / 2.0f, 0.02f);
        EXPECT_NEAR(element("right")->width, side, 0.02f);
        EXPECT_NEAR(element("image")->height, side, 0.02f);
    }
    LayoutContext context = {};
    layout_init(&context, document, &ui);
    for (float width : {900.0f, 600.0f, 900.0f}) {
        float expected = width == 600.0f ? 200.0f : (900.0f - 32.0f) / 3.0f;
        EXPECT_NEAR(measure_grid_height_at_width(&context, lam::view_as_block(element("grid")), width), expected, 0.02f);
        EXPECT_NEAR(element("grid")->width, 600.0f, 0.02f);
        EXPECT_NEAR(element("grid")->height, 200.0f, 0.02f);
        EXPECT_NEAR(element("wrapper")->y, 100.0f, 0.02f);
        EXPECT_NEAR(element("image")->height, 144.0f, 0.02f);
    }
    layout_cleanup(&context);
}

TEST_F(DynamicLayoutTest, RowCrossHeightUsesTheFlexedWidth) {
    load("<!doctype html><style>body{margin:0}*{box-sizing:border-box}#row{display:flex;"
         "align-items:flex-end;width:600px}#left{display:flex;flex-direction:column;"
         "flex:1 0 0;width:100px;height:min-content;gap:12px;align-items:flex-start}"
         "#label{margin:0;font:12px/16px monospace}#title{width:100%;height:auto}"
         "#text{margin:0;font:20px/24px monospace}#right{flex:none;width:200px;height:40px}"
         "#band{height:10px;width:600px}</style><div id='row'><div id='left'>"
         "<p id='label'>caption</p><div id='title'><p id='text'>AAAA BBBB CCCC DDDD</p>"
         "</div></div><div id='right'></div></div><div id='band'></div>");
    for (const char* style : {"width:100px;height:auto", "width:1px;height:min-content",
                              "width:auto;height:min-content", "width:100px;height:min-content"}) {
        SCOPED_TRACE(style);
        ASSERT_TRUE(element("left")->set_attribute("style", style));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        EXPECT_NEAR(element("left")->width, 400.0f, 0.1f);
        EXPECT_NEAR(element("row")->height, 52.0f, 0.1f);
        EXPECT_NEAR(element("right")->y, 12.0f, 0.1f);
        EXPECT_NEAR(element("band")->y, 52.0f, 0.1f);
    }
    for (float width : {600.0f, 360.0f, 600.0f}) {
        ASSERT_TRUE(element("row")->set_attribute("style", width == 360.0f ? "width:360px" : "width:600px"));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        EXPECT_NEAR(element("left")->width, width - 200.0f, 0.1f);
        EXPECT_NEAR(element("row")->height, width == 360.0f ? 76.0f : 52.0f, 0.1f);
    }
    LayoutContext context = {};
    layout_init(&context, document, &ui);
    for (bool used_width : {false, true, false, true}) {
        EXPECT_NEAR(calculate_max_content_height(&context, element("left"), 400.0f, false, used_width),
                    used_width ? 52.0f : 124.0f, 0.1f);
        EXPECT_NEAR(element("left")->width, 400.0f, 0.1f);
        EXPECT_NEAR(element("left")->height, 52.0f, 0.1f);
        EXPECT_NEAR(element("text")->height, 24.0f, 0.1f);
    }
    layout_cleanup(&context);
}

TEST_F(DynamicLayoutTest, ScriptingEnabledNoscriptCannotCreateBoxesThroughCssDisplay) {
    load("<!doctype html><style>body{margin:0}p{margin:0;height:20px}"
         "noscript{height:400px}#contents{display:contents}.flex{display:flex;gap:50px}"
         ".grid{display:grid;gap:50px}</style>"
         "<div><noscript id='contents'><span>Fallback contents</span></noscript><p id='one'>One</p></div>"
         "<div id='flex-parent' class='flex'><noscript id='flexed' style='display:block'>Fallback flex</noscript><p id='two'>Two</p></div>"
         "<div id='grid-parent' class='grid'><noscript id='gridded' style='display:block'>Fallback grid</noscript><p id='three'>Three</p></div>");
    ASSERT_NE(document, nullptr);
    EXPECT_FALSE(document->html_scripting_enabled);
    EXPECT_GT(element("flexed")->height, 0.0f);
    document->html_scripting_enabled = true;
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    for (const char* id : {"contents", "flexed", "gridded"}) {
        SCOPED_TRACE(id);
        EXPECT_EQ(element(id)->view_type, RDT_VIEW_NONE);
        EXPECT_NE(resolve_display_value(element(id)).outer, CSS_VALUE_NONE);
        ASSERT_NE(element(id)->first_child, nullptr);
    }
    EXPECT_FLOAT_EQ(element("one")->y, 0.0f);
    EXPECT_FLOAT_EQ(element("two")->y, 0.0f);
    EXPECT_FLOAT_EQ(element("three")->y, 0.0f);
    EXPECT_FLOAT_EQ(element("flex-parent")->y, 20.0f);
    EXPECT_FLOAT_EQ(element("grid-parent")->y, 40.0f);
}

TEST_F(DynamicLayoutTest, GridRatioHeightUsesConstrainedInlineSize) {
    load("<!doctype html><style>body{margin:0}.grid{display:grid;width:856px;"
         "grid-template-columns:repeat(4,minmax(0,1fr));place-items:center;gap:12px}"
         ".tile{display:flex;aspect-ratio:1;width:100%;max-width:56px}"
         "img{width:100%;height:100%}</style>"
         "<div id='image-grid' class='grid'><a id='image-tile' class='tile'>"
         "<img id='image' width='48' height='48'></a></div>"
         "<div id='empty-grid' class='grid'><a id='empty-tile' class='tile'></a></div>"
         "<div id='fixed-grid' class='grid'><a id='fixed-tile' class='tile' style='height:90px'></a></div>");
    for (float limit : {56.0f, 112.0f}) {
        if (limit == 112.0f) {
            ASSERT_TRUE(element("image-tile")->set_attribute("style", "max-width:112px"));
            ASSERT_TRUE(element("empty-tile")->set_attribute("style", "max-width:112px"));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, false);
        }
        EXPECT_FLOAT_EQ(element("image-grid")->height, limit);
        EXPECT_FLOAT_EQ(element("empty-grid")->height, limit);
        EXPECT_FLOAT_EQ(element("image-tile")->width, limit);
        EXPECT_FLOAT_EQ(element("image-tile")->height, limit);
        EXPECT_FLOAT_EQ(element("image")->width, limit);
        EXPECT_FLOAT_EQ(element("image")->height, limit);
        EXPECT_FLOAT_EQ(element("fixed-grid")->height, 90.0f);
        EXPECT_FLOAT_EQ(element("fixed-tile")->height, 90.0f);
    }
}

TEST_F(DynamicLayoutTest, IntrinsicDescendantPercentHeightUsesItsOwnContainingBlock) {
    load("<!doctype html><style>*{box-sizing:border-box}html{height:100%}"
         "body{margin:0;display:flex;flex-direction:column;min-height:100vh}"
         "main,.page,.rest{display:flex;flex-direction:column;flex-grow:1}"
         ".page{gap:120px;padding:20px}.hero{height:92vh;min-height:540px;max-height:1100px}"
         ".rest{margin:auto;width:100%;max-width:1080px}.section{margin:60px 0}"
         ".card{display:flex;flex-direction:column;overflow:hidden;padding:40px}"
         ".grid{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));place-items:center;gap:12px}"
         ".tile{display:flex;aspect-ratio:1;width:100%;max-width:56px}img{width:100%;height:100%}"
         "</style><div><main><div id='page' class='page'><div id='hero' class='hero'>Hero</div>"
         "<div id='rest' class='rest'><div id='section' class='section'><div class='card'>"
         "<div class='grid'><a id='tile' class='tile'><img id='image' width='48' height='48'></a></div>"
         "</div></div></div></div></main><footer style='height:400px'></footer></div>");
    for (float limit : {56.0f, 112.0f}) {
        if (limit == 112.0f) {
            ASSERT_TRUE(element("tile")->set_attribute("style", "max-width:112px"));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, false);
        }
        EXPECT_FLOAT_EQ(element("hero")->height, 736.0f);
        EXPECT_FLOAT_EQ(element("section")->height, limit + 80.0f);
        EXPECT_FLOAT_EQ(element("rest")->height, limit + 200.0f);
        EXPECT_FLOAT_EQ(element("page")->height, limit + 1096.0f);
        EXPECT_FLOAT_EQ(element("image")->height, limit);
    }
}

TEST_F(DynamicLayoutTest, MaximumConstraintPreservesDefiniteFlexMainAxis) {
    load("<!doctype html><style>*{box-sizing:border-box}body{margin:0}"
         "#column{height:736px;width:900px;max-height:1100px;display:flex;flex-direction:column}"
         "#fill,#inner,#overlay{height:100%}#inner{min-height:600px}"
         "#overlay{padding-top:120px;position:relative;display:flex}"
         "#marker{position:absolute;bottom:0;width:100px;height:100px}"
         "#row{display:flex;width:736px;max-width:1100px}#half{flex:0 0 50%;height:10px}"
         "</style><div id='column'><div id='fill'><div id='inner'>"
         "<div id='overlay'><div id='marker'></div></div></div></div></div>"
         "<div id='row'><div id='half'></div></div>");
    const char* height_limits[] = {"max-height:1100px", "max-height:600px", "max-height:none"};
    const char* width_limits[] = {"max-width:1100px", "max-width:600px", "max-width:none"};
    const float sizes[] = {736.0f, 600.0f, 736.0f};
    for (int phase = 0; phase < 3; phase++) {
        SCOPED_TRACE(phase);
        if (phase) {
            ASSERT_TRUE(element("column")->set_attribute("style", height_limits[phase]));
            ASSERT_TRUE(element("row")->set_attribute("style", width_limits[phase]));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, false);
        }
        EXPECT_FLOAT_EQ(element("column")->height, sizes[phase]);
        EXPECT_FLOAT_EQ(element("fill")->height, sizes[phase]);
        EXPECT_FLOAT_EQ(element("inner")->height, sizes[phase]);
        EXPECT_FLOAT_EQ(element("overlay")->height, sizes[phase]);
        EXPECT_FLOAT_EQ(element("marker")->y, sizes[phase] - 100.0f);
        EXPECT_FLOAT_EQ(element("row")->width, sizes[phase]);
        EXPECT_FLOAT_EQ(element("half")->width, sizes[phase] / 2.0f);
    }
}

TEST_F(DynamicLayoutTest, MathGapsUseOwnerUnitsAcrossLayoutModes) {
    load("<!doctype html><style>:root{font-size:16px;--spacing:.25rem}body{margin:0}"
         ".item{width:10px;height:10px}#row,#column,#em,#percent,#negative{display:flex}"
         "#row{gap:calc(var(--spacing) * 10)}"
         "#column{flex-direction:column;row-gap:max(8px,1rem)}"
         "#grid{display:grid;grid-template-columns:10px 10px;"
         "gap:clamp(8px,1rem,30px) calc(3px * 4)}"
         "#em{font-size:10px;column-gap:calc(2 * 1em)}"
         "#percent{width:400px;column-gap:10%}"
         "#negative{gap:calc(4px - 10px)}"
         "#multicol{width:240px;height:40px;column-count:2;column-fill:auto;"
         "column-gap:calc(2px * 10)}#multicol>div{height:20px}</style>"
         "<div id='row'><div class='item'></div><div id='row-next' class='item'></div></div>"
         "<div id='column'><div class='item'></div><div id='column-next' class='item'></div></div>"
         "<div id='grid'><div class='item'></div><div id='grid-next' class='item'></div>"
         "<div id='grid-row' class='item'></div></div>"
         "<div id='em'><div class='item'></div><div id='em-next' class='item'></div></div>"
         "<div id='percent'><div class='item'></div><div id='percent-next' class='item'></div></div>"
         "<div id='negative'><div class='item'></div><div id='negative-next' class='item'></div></div>"
         "<div id='multicol'><div></div><div></div><div id='column-two'></div><div></div></div>");
    for (int phase = 0; phase < 2; phase++) {
        SCOPED_TRACE(phase);
        if (phase) {
            ASSERT_TRUE(document->root->set_attribute("style", "font-size:20px"));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, false);
        }
        EXPECT_FLOAT_EQ(element("row-next")->x, phase ? 60.0f : 50.0f);
        EXPECT_FLOAT_EQ(element("column-next")->y, phase ? 30.0f : 26.0f);
        EXPECT_FLOAT_EQ(element("grid-next")->x, 22.0f);
        EXPECT_FLOAT_EQ(element("grid-row")->y, phase ? 30.0f : 26.0f);
        EXPECT_FLOAT_EQ(element("em-next")->x, 30.0f);
        EXPECT_FLOAT_EQ(element("percent-next")->x, 50.0f);
        EXPECT_FLOAT_EQ(element("negative-next")->x, 10.0f);
        EXPECT_FLOAT_EQ(element("column-two")->x, 130.0f);
    }
}

TEST_F(DynamicLayoutTest, IntrinsicVariableMaximumConstrainsNestedFlexContributions) {
    StrBuf* source = strbuf_create("<!doctype html><style>body{margin:0}"
        ".row{display:flex;width:400px;gap:20px}.column{display:flex;flex-direction:column}"
        ".heading{width:100px;height:10px}.copy{margin:0;font:10px/10px monospace}"
        ".picture{flex:0 1 200px;min-width:0;height:10px}"
        "#literal .copy{max-width:300px}"
        "#variable .copy{--cap:300px;max-width:var(--cap)}"
        "#font .copy{--cap:30em;max-width:var(--cap)}"
        "#function .copy{--cap:20em;max-width:calc(var(--cap) + 100px)}"
        "#math .copy{--cap:30em;max-width:calc(var(--cap) + 0%)}"
        "</style>");
    const char* variants[] = {"literal", "variable", "font", "function", "math", "unconstrained"};
    for (const char* variant : variants) {
        strbuf_append_format(source, "<div id='%s' class='row'><div id='%s-column' class='column'>"
            "<div class='heading'></div><p id='%s-copy' class='copy'>", variant, variant, variant);
        for (int word = 0; word < 30; word++) strbuf_append_str(source, "content ");
        strbuf_append_format(source, "</p></div><div id='%s-picture' class='picture'></div></div>", variant);
    }
    load(source->str);
    strbuf_free(source);
    for (int phase = 0; phase < 2; phase++) {
        if (phase) {
            ASSERT_TRUE(element("literal-copy")->set_attribute("style", "max-width:200px"));
            ASSERT_TRUE(element("variable-copy")->set_attribute("style", "--cap:200px"));
            ASSERT_TRUE(element("font-copy")->set_attribute("style", "--cap:20em"));
            ASSERT_TRUE(element("function-copy")->set_attribute("style", "--cap:10em"));
            ASSERT_TRUE(element("math-copy")->set_attribute("style", "--cap:20em"));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, false);
        }
        for (const char* variant : variants) {
            SCOPED_TRACE(variant);
            SCOPED_TRACE(phase);
            if (strcmp(variant, "unconstrained") == 0) continue;
            char column_id[32], picture_id[32];
            snprintf(column_id, sizeof(column_id), "%s-column", variant);
            snprintf(picture_id, sizeof(picture_id), "%s-picture", variant);
            bool cyclic = strcmp(variant, "math") == 0;
            EXPECT_NEAR(element(column_id)->width, cyclic ? element("unconstrained-column")->width
                : phase ? 190.0f : 228.0f, 0.1f);
            EXPECT_NEAR(element(picture_id)->width, cyclic ? element("unconstrained-picture")->width
                : phase ? 190.0f : 152.0f, 0.1f);
        }
    }
}

TEST_F(DynamicLayoutTest, IntrinsicImageCssOverrideDoesNotRestoreHtmlWidthHint) {
    ASSERT_EQ(write_text_file_atomic("temp/intrinsic-natural.svg",
        "<svg xmlns='http://www.w3.org/2000/svg' width='300' height='100'>"
        "<rect width='300' height='100' fill='red'/></svg>"), 0);
    StrBuf* source = strbuf_create("<!doctype html><style>body{margin:0}"
        ".row{display:flex;width:400px}.text{flex:0 0 200px}.picture{min-width:0}"
        "img{height:auto}#percent img{width:100%}#automatic img{width:auto}"
        "#variable img{--image-width:100%;width:var(--image-width)}"
        "#logical img{inline-size:100%}#fixed img{width:150px}</style>");
    const char* variants[] = {"percent", "automatic", "variable", "logical", "hint", "fixed"};
    for (const char* variant : variants) {
        strbuf_append_format(source, "<div id='%s' class='row'><div class='text'></div>"
            "<div id='%s-picture' class='picture'><img id='%s-image' "
            "src='intrinsic-natural.svg' width='100' height='100'></div></div>",
            variant, variant, variant);
    }
    load(source->str);
    strbuf_free(source);
    for (int phase = 0; phase < 2; phase++) {
        if (phase) {
            for (const char* variant : variants) {
                char image_id[32];
                snprintf(image_id, sizeof(image_id), "%s-image", variant);
                ASSERT_TRUE(element(variant)->set_attribute("style", "width:500px"));
                ASSERT_TRUE(element(image_id)->set_attribute("width", "80"));
            }
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, false);
        }
        for (const char* variant : variants) {
            SCOPED_TRACE(variant);
            SCOPED_TRACE(phase);
            float expected = strcmp(variant, "hint") == 0 ? (phase ? 80.0f : 100.0f)
                : strcmp(variant, "fixed") == 0 ? 150.0f : phase ? 300.0f : 200.0f;
            char picture_id[32], image_id[32];
            snprintf(picture_id, sizeof(picture_id), "%s-picture", variant);
            snprintf(image_id, sizeof(image_id), "%s-image", variant);
            EXPECT_NEAR(element(picture_id)->width, expected, 0.1f);
            float image_width = strcmp(variant, "automatic") == 0 ? 300.0f : expected;
            EXPECT_NEAR(element(image_id)->width, image_width, 0.1f);
            EXPECT_NEAR(element(image_id)->height, image_width / 3.0f, 0.1f);
        }
    }
}

#ifdef __APPLE__
TEST(UiSessionTest, OnlyWindowThreadCanOptInToHiddenGlfw) {
    const char* setting = "LAMBDA_HEADLESS_GLFW_WINDOW";
    bool inherited = getenv(setting) != nullptr;
    if (!inherited) ASSERT_EQ(setenv(setting, "1", 0), 0);
    bool windowless = false;
    auto measure = [](void* result) -> void* {
        UiContext ui = {};
        if (ui_context_init(&ui, true, 1.0f) == 0) {
            *(bool*)result = ui.headless && !ui.window;
            ui_context_cleanup(&ui);
        }
        return nullptr;
    };
    pthread_t worker;
    int error = pthread_create(&worker, nullptr, measure, &windowless);
    if (!error) error = pthread_join(worker, nullptr);
    if (!inherited) unsetenv(setting);
    ASSERT_EQ(error, 0);
    EXPECT_TRUE(windowless);
}
#endif

TEST(UiSessionTest, OwnedEphemeralBrowsingSessionEndsWithUi) {
    UiContext ui = {};
    ASSERT_EQ(ui_context_init(&ui, true, 1.0f), 0);
    ASSERT_TRUE(ui.ensure_browsing_session());
    CookieJar* jar = session_cookie_jar(ui.browsing_session);
    ASSERT_NE(jar, nullptr);
    BrowsingSession* initial = ui.browsing_session;
    ASSERT_TRUE(ui.ensure_browsing_session());
    EXPECT_EQ(ui.browsing_session, initial);
    cookie_jar_store(jar, "https://session.test/", "token=kept; Path=/");
    char* value = cookie_jar_build_document_cookie(jar, "https://session.test/");
    EXPECT_STREQ(value, "token=kept");
    mem_free(value);
    ASSERT_TRUE(ui_context_cleanup(&ui));
    EXPECT_EQ(ui.browsing_session, nullptr);
    EXPECT_FALSE(ui.owned_browsing_session);

    ASSERT_EQ(ui_context_init(&ui, true, 1.0f), 0);
    ASSERT_TRUE(ui.ensure_browsing_session());
    jar = session_cookie_jar(ui.browsing_session);
    EXPECT_EQ(cookie_jar_count(jar), 0);
    value = cookie_jar_build_document_cookie(jar, "https://session.test/");
    EXPECT_EQ(value, nullptr);
    mem_free(value);
    EXPECT_TRUE(ui_context_cleanup(&ui));
}

TEST(UiSessionTest, BorrowedBrowsingSessionSurvivesUiCleanup) {
    UiContext ui = {};
    ASSERT_EQ(ui_context_init(&ui, true, 1.0f), 0);
    BrowsingSession* borrowed = session_create(nullptr, nullptr);
    ASSERT_NE(borrowed, nullptr);
    ui.browsing_session = borrowed;
    ASSERT_TRUE(ui.ensure_browsing_session());
    EXPECT_EQ(ui.browsing_session, borrowed);
    EXPECT_FALSE(ui.owned_browsing_session);
    cookie_jar_store(session_cookie_jar(borrowed), "https://session.test/", "borrowed=alive; Path=/");
    ASSERT_TRUE(ui_context_cleanup(&ui));
    EXPECT_EQ(ui.browsing_session, borrowed);
    char* value = cookie_jar_build_document_cookie(session_cookie_jar(borrowed),
        "https://session.test/");
    EXPECT_STREQ(value, "borrowed=alive");
    mem_free(value);
    ui.browsing_session = nullptr;
    session_destroy(borrowed);
}

TEST_F(DynamicLayoutTest, GridPercentageContributionsUseTheUnsolvedArea) {
    const struct {
        const char* name;
        const char* style;
        float fraction;
        float fixed_width;
    } variants[] = {
        {"full", "width:100%", 1.0f, -1.0f},
        {"half", "width:50%", 0.5f, -1.0f},
        {"math", "width:calc(100% - 0px)", 1.0f, -1.0f},
        {"variable", "--fill:100%;width:var(--fill)", 1.0f, -1.0f},
        {"automatic", "width:auto", 1.0f, -1.0f},
        {"minimum", "width:100%;min-width:300px", 1.0f, -1.0f},
        {"maximum", "width:100%;max-width:300px", 1.0f, 300.0f},
        {"percent-max", "width:auto;max-width:50%", 0.5f, -1.0f},
        {"fixed", "width:600px", 1.0f, 600.0f}
    };
    StrBuf* source = strbuf_create("<!doctype html><style>body{margin:0}"
        ".grid{display:grid;width:var(--grid-width,1160px);grid-template-columns:1fr 1fr;gap:64px}"
        ".column{display:flex;flex-direction:column;align-items:flex-start}"
        ".copy{width:160px;height:20px}.picture{width:560px;height:80px;margin-right:-180px}"
        "</style>");
    for (const auto& variant : variants) {
        strbuf_append_format(source, "<div class='grid'><div id='%s' class='column' style='%s'>"
            "<div class='copy'></div></div><div id='%s-peer'><div class='picture'></div></div></div>",
            variant.name, variant.style, variant.name);
    }
    load(source->str);
    strbuf_free(source);
    for (int phase = 0; phase < 2; phase++) {
        if (phase) {
            ASSERT_TRUE(document->root->set_attribute("style", "--grid-width:1080px"));
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, false);
        }
        float track = phase ? 508.0f : 548.0f;
        for (const auto& variant : variants) {
            SCOPED_TRACE(variant.name);
            SCOPED_TRACE(phase);
            char peer_id[32];
            snprintf(peer_id, sizeof(peer_id), "%s-peer", variant.name);
            float expected = variant.fixed_width >= 0.0f ? variant.fixed_width
                : track * variant.fraction;
            EXPECT_FLOAT_EQ(element(variant.name)->width, expected);
            EXPECT_FLOAT_EQ(element(peer_id)->x,
                strcmp(variant.name, "fixed") == 0 ? 664.0f : track + 64.0f);
        }
    }
}

TEST_F(DynamicLayoutTest, RootRelativeFontSizesPublishTheComputedRemBasis) {
    load("<!doctype html><style>html{font-size:clamp(.875rem,.25rem + .8333vw,1rem);"
         "padding:1rem;box-sizing:border-box}body{margin:0}"
         "#box{width:10rem;height:2rem}#math{width:calc(2rem + 10px);height:1rem}"
         "#label{font:4rem/1 Arial;margin:0;white-space:nowrap}</style>"
         "<body id='body'><div id='box'></div><div id='math'></div><h1 id='label'>root units</h1></body>");
    const struct {
        const char* style;
        float font_size;
        float scale;
        float viewport;
    } variants[] = {
        {"", 14.0f, 1.0f, 1200.0f},
        {"font-size:.75rem", 12.0f, 1.0f, 1200.0f},
        {"font-size:2rem", 32.0f, 1.0f, 1200.0f},
        {"--font:.875rem;font-size:var(--font)", 14.0f, 1.0f, 1200.0f},
        {"font-size:calc(.5rem + 6px)", 14.0f, 1.0f, 1200.0f},
        {"font:.875rem/1.5 Arial", 14.0f, 1.0f, 1200.0f},
        {"font-size:14px", 14.0f, 1.0f, 1200.0f},
        {"font-size:.875rem;zoom:2", 14.0f, 2.0f, 1200.0f},
        {"", 16.0f, 1.0f, 1600.0f}
    };
    for (const auto& variant : variants) {
        SCOPED_TRACE(variant.style);
        ASSERT_TRUE(document->root->set_attribute("style", variant.style));
        ui.viewport_width = variant.viewport;
        for (int repeat = 0; repeat < 2; repeat++) {
            SCOPED_TRACE(repeat);
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, false);
            ASSERT_NE(document->root->font, nullptr);
            ASSERT_NE(element("label")->font, nullptr);
            EXPECT_FLOAT_EQ(document->root->fontp()->font_size, variant.font_size);
            EXPECT_FLOAT_EQ(element("label")->fontp()->font_size, variant.font_size * 4.0f);
            EXPECT_FLOAT_EQ(element("box")->width, variant.font_size * variant.scale * 10.0f);
            EXPECT_FLOAT_EQ(element("box")->height, variant.font_size * variant.scale * 2.0f);
            EXPECT_FLOAT_EQ(document->root->boundary()->padding.left, variant.font_size * variant.scale);
            EXPECT_FLOAT_EQ(element("math")->width, (variant.font_size * 2.0f + 10.0f) * variant.scale);
            EXPECT_FLOAT_EQ(element("label")->height, variant.font_size * variant.scale * 4.0f);
        }
    }
}

TEST_F(DynamicLayoutTest, AbsoluteGridAreasSizeTheChildBeforeItsContents) {
    const char* source = "<!doctype html><style>body{margin:0}"
         "#outer{position:relative;width:600px;height:400px}"
         "#grid{display:grid;position:relative;width:300px;height:200px;"
         "padding:10px 20px;border:2px solid;grid-template-columns:100px 200px;"
         "grid-template-rows:80px 120px;grid-template-areas:'copy photo' 'copy photo'}"
         "#subject{position:absolute;inset:0}#inner{width:100%;height:100%}</style>"
         "<div id='outer'><div id='grid'><div id='subject'><div id='inner'></div>"
         "</div></div></div>";
    struct Case {
        const char* style;
        const char* grid_style;
        float x, y, width, height, decoration;
    };
    const Case cases[] = {
        {"grid-area:photo", "", 122.0f, 12.0f, 200.0f, 200.0f, 0.0f},
        {"grid-column:2/3;grid-row:1/3", "", 122.0f, 12.0f, 200.0f, 200.0f, 0.0f},
        {"grid-area:photo;inset:10%", "", 142.0f, 32.0f, 160.0f, 160.0f, 0.0f},
        {"grid-area:photo;width:80px;height:50px", "", 122.0f, 12.0f, 80.0f, 50.0f, 0.0f},
        {"grid-area:photo;max-width:150px;max-height:100px", "", 122.0f, 12.0f, 150.0f, 100.0f, 0.0f},
        {"grid-area:photo;padding:5px;border:2px solid", "", 122.0f, 12.0f, 200.0f, 200.0f, 7.0f},
        {"grid-area:photo;width:calc(100% - 20px);height:50%", "", 122.0f, 12.0f, 180.0f, 100.0f, 0.0f},
        {"grid-column:2/3;grid-row:1/3", "position:static", 0.0f, 0.0f, 600.0f, 400.0f, 0.0f},
        {"position:fixed;grid-column:2/3;grid-row:1/3", "", 0.0f, 0.0f, 1200.0f, 800.0f, 0.0f}
    };
    for (const Case& test : cases) {
        if (document) {
            ui.document = nullptr;
            free_document(document);
            document = nullptr;
        }
        load(source);
        ASSERT_NE(document, nullptr);
        SCOPED_TRACE(test.style);
        ASSERT_TRUE(element("grid")->set_attribute("style", test.grid_style));
        ASSERT_TRUE(element("subject")->set_attribute("style", test.style));
        for (int pass = 0; pass < 2; pass++) {
            SCOPED_TRACE(pass);
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, true);
            DomElement* subject = element("subject");
            DomElement* inner = element("inner");
            ASSERT_NE(subject, nullptr);
            ASSERT_NE(inner, nullptr);
            EXPECT_FLOAT_EQ(subject->x, test.x);
            EXPECT_FLOAT_EQ(subject->y, test.y);
            EXPECT_FLOAT_EQ(subject->width, test.width);
            EXPECT_FLOAT_EQ(subject->height, test.height);
            // native child positions are relative to the parent's border box.
            EXPECT_FLOAT_EQ(inner->x, test.decoration);
            EXPECT_FLOAT_EQ(inner->y, test.decoration);
            EXPECT_FLOAT_EQ(inner->width, test.width - test.decoration * 2.0f);
            EXPECT_FLOAT_EQ(inner->height, test.height - test.decoration * 2.0f);
        }
    }
}

TEST_F(DynamicLayoutTest, NestedGridContentRetainsItsFormattedBorderHeight) {
    const char* source = "<!doctype html><style>body{margin:0}"
        "#outer{display:grid;width:300px;align-items:start;grid-template-columns:1fr}"
        "#inner{display:grid;grid-template-columns:1fr;grid-template-rows:40px 60px;"
        "gap:10px;padding:10px 20px;border:2px solid}</style>"
        "<div id='outer'><div id='inner'><div id='first'></div><div id='second'></div></div></div>";
    const struct {
        const char* parent;
        const char* child;
        float height, parent_height, y;
    } cases[] = {
        {"", "", 134.0f, 134.0f, 0.0f},
        {"height:300px", "", 134.0f, 300.0f, 0.0f},
        {"height:300px;align-items:center", "", 134.0f, 300.0f, 83.0f},
        {"height:300px;align-items:stretch", "", 300.0f, 300.0f, 0.0f},
        {"height:300px", "height:180px", 204.0f, 300.0f, 0.0f}
    };
    for (const auto& test : cases) {
        if (document) {
            ui.document = nullptr;
            free_document(document);
            document = nullptr;
        }
        load(source);
        ASSERT_NE(document, nullptr);
        ASSERT_TRUE(element("outer")->set_attribute("style", test.parent));
        ASSERT_TRUE(element("inner")->set_attribute("style", test.child));
        for (int pass = 0; pass < 2; pass++) {
            SCOPED_TRACE(test.parent);
            SCOPED_TRACE(test.child);
            SCOPED_TRACE(pass);
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, true);
            EXPECT_FLOAT_EQ(element("inner")->height, test.height);
            EXPECT_FLOAT_EQ(element("outer")->height, test.parent_height);
            EXPECT_FLOAT_EQ(element("inner")->y, test.y);
            EXPECT_FLOAT_EQ(element("first")->y, 12.0f);
            EXPECT_FLOAT_EQ(element("second")->y, 62.0f);
        }
    }
}

TEST_F(DynamicLayoutTest, MinContentMinimumPreservesPreferredInlineWidth) {
    load("<!doctype html><style>body{margin:0}.host{display:inline-block}"
         ".contents{min-width:min-content;border:0;padding:0;margin:0}"
         "span,input,button{display:inline-block;box-sizing:border-box;height:40px;"
         "padding:0;margin:0;border:0;vertical-align:top}"
         "span{width:30px}input{width:220px}button{width:50px}</style>"
         "<form class='host' id='form'><fieldset class='contents' id='fieldset'>"
         "<span></span><input><button></button></fieldset></form>"
         "<div class='host' id='host'><section class='contents' id='section'>"
         "<span></span><input><button></button></section></div>");
    for (const char* minimum : {"min-width:0", "min-width:min-content",
                                "min-width:max-content", "min-width:min-content"}) {
        SCOPED_TRACE(minimum);
        for (const char* id : {"fieldset", "section"})
            ASSERT_TRUE(element(id)->set_attribute("style", minimum));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        for (const char* id : {"form", "fieldset", "host", "section"}) {
            SCOPED_TRACE(id);
            EXPECT_NEAR(element(id)->width, 300.0f, 0.1f);
            EXPECT_NEAR(element(id)->height, 40.0f, 0.1f);
        }
    }
    ASSERT_TRUE(element("section")->set_attribute("style", "min-width:min-content;width:400px"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    EXPECT_NEAR(element("host")->width, 400.0f, 0.1f);
    ASSERT_TRUE(element("section")->set_attribute("style", "min-width:0;max-width:min-content"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    EXPECT_NEAR(element("host")->width, 220.0f, 0.1f);
}

TEST_F(DynamicLayoutTest, IntrinsicKeywordsClampDefiniteFloatContributions) {
    StrBuf* html = strbuf_create("<!doctype html><style>body{margin:0}"
        ".wrapper{display:inline-block;vertical-align:top}"
        ".float{float:left;border:3px solid;padding:2px;font-size:0}"
        "span{display:inline-block;height:10px}.first{width:30px}.second{width:70px}</style>");
    ASSERT_NE(html, nullptr);
    const float widths[] = {0.0f, 90.0f, 200.0f};
    for (unsigned i = 0; i < sizeof(widths) / sizeof(*widths); i++)
        strbuf_append_format(html,
            "<div class='wrapper' style='width:%gpx'><div class='float' id='float%u'>"
            "<div id='child%u'><span class='first'></span><span class='second'></span></div></div></div>",
            widths[i], i, i);
    load(html->str);
    strbuf_free(html);
    const struct { const char* style; float width; } cases[] = {
        {"width:0;min-width:min-content", 70.0f},
        {"width:50px;min-width:min-content", 70.0f},
        {"width:160px;min-width:min-content", 160.0f},
        {"width:0;min-width:max-content", 100.0f},
        {"width:160px;min-width:max-content", 160.0f},
        {"width:160px;max-width:min-content", 70.0f},
        {"width:160px;max-width:max-content", 100.0f},
        {"width:160px;min-width:min-content;max-width:50px", 70.0f},
        {"width:160px;min-width:90px;max-width:min-content", 90.0f},
    };
    for (const auto& test : cases) {
        SCOPED_TRACE(test.style);
        for (const char* id : {"child0", "child1", "child2"})
            ASSERT_TRUE(element(id)->set_attribute("style", test.style));
        for (unsigned pass = 0; pass < 2; pass++) {
            SCOPED_TRACE(pass);
            radiant_recascade_document(document);
            layout_html_doc(&ui, document, false);
            for (const char* id : {"child0", "child1", "child2"}) {
                SCOPED_TRACE(id);
                EXPECT_NEAR(element(id)->width, test.width, 0.1f);
            }
            for (const char* id : {"float0", "float1", "float2"}) {
                SCOPED_TRACE(id);
                EXPECT_NEAR(element(id)->width, test.width + 10.0f, 0.1f);
            }
        }
    }
}

TEST_F(DynamicLayoutTest, FitContentLimitsRetainNaturalContributions) {
    load("<!doctype html><style>body{margin:0}.host{width:fit-content}"
         "span{display:inline-block;width:50px}</style>"
         "<div class='host' id='minimum'><div id='min-child' style='width:10px;min-width:fit-content'>"
         "<span></span><span></span></div></div>"
         "<div class='host' id='maximum'><div id='max-child' style='width:200px;max-width:fit-content'>"
         "<span></span><span></span></div></div>");
    for (const char* id : {"minimum", "min-child", "maximum", "max-child"}) {
        SCOPED_TRACE(id);
        EXPECT_FLOAT_EQ(element(id)->width, 100.0f);
    }
}

TEST_F(DynamicLayoutTest, InheritedAxisSizesKeepComputedPercentagesAndLengths) {
    struct Case {const char* width; const char* extra; const char* child;
                 float parent_width; float child_width;};
    const Case cases[] = {
        {"100%", "", "", 600.0f, 560.0f},
        {"50%", "", "", 300.0f, 130.0f},
        {"200px", "max-width:150px", "", 150.0f, 200.0f},
        {"auto", "", "", 600.0f, 560.0f},
        {"20em", "font-size:10px", "font-size:20px", 200.0f, 200.0f},
        {"calc(50% - 2em)", "font-size:10px", "font-size:20px", 280.0f, 100.0f},
        {"var(--size)", "--size:50%", "", 300.0f, 130.0f}
    };
    StrBuf* html = strbuf_create("<!doctype html><style>body{margin:0}*{box-sizing:border-box}"
        ".outer{display:flex;flex-direction:column;width:600px}"
        ".card{padding:20px}.child{width:inherit;height:10px}</style>");
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        strbuf_append_format(html,
            "<div class='outer'><div class='card' id='parent%u' style='width:%s;%s'>"
            "<div class='child' id='child%u' style='%s'>%s</div></div></div>",
            i, cases[i].width, cases[i].extra, i, cases[i].child,
            i ? "" : "<img style='display:block;width:100%;height:auto' "
                "src=\"data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' "
                "width='200' height='200'%3E%3C/svg%3E\">");
    strbuf_append_str(html,
        "<div class='outer' style='height:400px;width:200px'>"
        "<div id='heightparent' style='height:50%;width:100px;padding:10px'>"
        "<div id='heightchild' style='height:inherit;width:20px;font-size:20px'>"
        "<div id='heightgrandchild' style='height:inherit;width:10px'></div>"
        "</div></div></div>");
    load(html->str);
    strbuf_free(html);
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        SCOPED_TRACE(cases[i].width);
        char parent_id[24], child_id[24];
        snprintf(parent_id, sizeof(parent_id), "parent%u", i);
        snprintf(child_id, sizeof(child_id), "child%u", i);
        EXPECT_NEAR(element(parent_id)->width, cases[i].parent_width, 0.1f);
        EXPECT_NEAR(element(child_id)->width, cases[i].child_width, 0.1f);
    }
    EXPECT_NEAR(element("heightparent")->height, 200.0f, 0.1f);
    EXPECT_NEAR(element("heightchild")->height, 90.0f, 0.1f);
    EXPECT_NEAR(element("heightgrandchild")->height, 45.0f, 0.1f);
    ASSERT_TRUE(element("heightparent")->set_attribute("style",
        "height:calc(50% - 2em);width:100px;padding:10px;font-size:10px"));
    ASSERT_TRUE(element("parent0")->set_attribute("style", "width:50%"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    EXPECT_NEAR(element("parent0")->width, 300.0f, 0.1f);
    EXPECT_NEAR(element("child0")->width, 130.0f, 0.1f);
    EXPECT_NEAR(element("heightparent")->height, 180.0f, 0.1f);
    EXPECT_NEAR(element("heightchild")->height, 60.0f, 0.1f);
    EXPECT_NEAR(element("heightgrandchild")->height, 10.0f, 0.1f);
}

TEST_F(DynamicLayoutTest, GridMeasuresFlexItemBeforeAssigningRowHeight) {
    load("<!doctype html><style>body{margin:0}"
         ".grid{display:grid;grid-template-columns:200px}"
         ".tile{display:flex;flex-direction:column;border:1px solid;overflow:hidden}"
         ".part{height:80px;flex:none}</style>"
         "<div class='grid' id='auto'><div class='tile' id='tile'>"
         "<div class='part'></div><div class='part'></div></div></div>"
         "<div class='grid' style='grid-template-rows:100px'><div class='tile' id='fixed'>"
         "<div class='part'></div><div class='part'></div></div></div>");
    EXPECT_NEAR(element("auto")->height, 162.0f, 0.1f);
    EXPECT_NEAR(element("tile")->height, 162.0f, 0.1f);
    EXPECT_NEAR(element("fixed")->height, 100.0f, 0.1f);
}

TEST_F(DynamicLayoutTest, SvgPercentageViewportDimensionsDoNotInflateIntrinsicRows) {
    struct Case {float icon, percentage, ratio, svg_size, height; const char* extra;};
    const Case cases[] = {
        {10, 100, 1, 10, 300, ""}, {80, 50, 2, 40, 300, ""},
        {40, 200, 1, 80, 360, ""}, {0, 100, 1, 0, 300, ""},
        {10, 100, 1, 40, 320, "min-width:40px"},
        {80, 100, 1, 12, 300, "max-width:12px"},
        {10, 100, 1, 16, 300, "width:16px;height:auto"}
    };
    StrBuf* source = strbuf_create("<!doctype html><style>*{box-sizing:border-box}body{margin:0}"
        ".grid{display:grid;width:400px}.article{display:flex;flex-direction:column}"
        ".card{padding:20px;overflow:hidden}.heading{height:40px}"
        ".link{display:flex;align-items:flex-start}.icon{flex:none}"
        ".label{height:20px;width:80px}.media{margin-top:20px;width:100%;aspect-ratio:2}"
        "svg{display:block}</style>");
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const Case& test = cases[i];
        strbuf_append_format(source,
            "<div class='grid'><div><div class='article'><div class='card' id='card%u'>"
            "<div class='heading'></div><div class='link'><div class='icon' style='width:%gpx'>"
            "<svg id='svg%u' width='%g%%' height='100%%' viewBox='0 0 %g 1' style='%s'></svg>"
            "</div><div class='label'></div></div><div class='media'></div></div></div></div></div>",
            i, test.icon, i, test.percentage, test.ratio, test.extra);
    }
    load(source->str);
    strbuf_free(source);
    LayoutContext context = {};
    layout_init(&context, document, &ui);
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        SCOPED_TRACE(i);
        char card_id[24], svg_id[24];
        snprintf(card_id, sizeof(card_id), "card%u", i);
        snprintf(svg_id, sizeof(svg_id), "svg%u", i);
        DomElement* card = element(card_id);
        DomElement* svg = element(svg_id);
        EXPECT_NEAR(card->height, cases[i].height, 0.1f);
        EXPECT_NEAR(svg->width, cases[i].svg_size, 0.1f);
        EXPECT_NEAR(svg->height, cases[i].svg_size / cases[i].ratio, 0.1f);
        float x = svg->x, y = svg->y, width = svg->width, height = svg->height;
        for (float query_width : {360.0f, 160.0f, 360.0f}) {
            EXPECT_NEAR(calculate_max_content_height(&context, card, query_width, false, true),
                cases[i].height - (360.0f - query_width) * 0.5f, 0.1f);
            EXPECT_FLOAT_EQ(svg->x, x); EXPECT_FLOAT_EQ(svg->y, y);
            EXPECT_FLOAT_EQ(svg->width, width); EXPECT_FLOAT_EQ(svg->height, height);
        }
    }
    layout_cleanup(&context);
    ASSERT_TRUE(element("svg0")->set_attribute("width", "400%"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    EXPECT_NEAR(element("svg0")->width, 40.0f, 0.1f);
    EXPECT_NEAR(element("card0")->height, 320.0f, 0.1f);
}

TEST_F(DynamicLayoutTest, SvgInheritedSnapshotsRetainOwnersAndInvalidateWithAncestorStyles) {
    load("<!doctype html><style>.theme{--ink:red;fill:var(--ink);stroke:blue;"
         "stroke-width:3px;color:purple;opacity:.5}.green{--ink:green;fill:var(--ink);"
         "stroke:black;color:navy;opacity:.75}</style>"
         "<svg width='200' height='100'><g id='ancestor' class='theme'><g id='middle'>"
         "<rect id='first' width='10' height='10'/><rect id='second' fill='inherit' width='10' height='10'/>"
         "<rect id='attribute' fill='lime' width='10' height='10'/>"
         "<rect id='initial' fill='initial' width='10' height='10'/>"
         "<rect id='unset' fill='unset' width='10' height='10'/>"
         "<rect id='explicit' opacity='inherit' width='10' height='10'/>"
         "</g></g></svg>");
    char buffer[128];
    for (const char* css_class : {"theme", "green", "theme"}) {
        SCOPED_TRACE(css_class);
        ASSERT_TRUE(element("ancestor")->set_attribute("class", css_class));
        radiant_recascade_document(document);
        bool green = strcmp(css_class, "green") == 0;
        for (const char* id : {"first", "second", "unset"}) {
            bool from_css = false;
            DomElement* owner = nullptr;
            ASSERT_NE(svg_get_dom_presentation_property(element(id), "fill", true,
                buffer, sizeof(buffer), &from_css, nullptr, &owner), nullptr);
            EXPECT_STREQ(buffer, green ? "green" : "red");
            EXPECT_TRUE(from_css);
            EXPECT_EQ(owner, element("ancestor"));
            EXPECT_STREQ(svg_get_dom_presentation_property(element(id), "stroke", true,
                buffer, sizeof(buffer)), green ? "black" : "blue");
            EXPECT_STREQ(svg_get_dom_presentation_property(element(id), "color", true,
                buffer, sizeof(buffer)), green ? "navy" : "purple");
        }
        EXPECT_STREQ(svg_get_dom_presentation_property(element("attribute"), "fill", true,
            buffer, sizeof(buffer)), "lime");
        EXPECT_STREQ(svg_get_dom_presentation_property(element("initial"), "fill", true,
            buffer, sizeof(buffer)), "black");
        EXPECT_EQ(svg_get_dom_presentation_property(element("first"), "opacity", false,
            buffer, sizeof(buffer)), nullptr);
        // an explicit inherit reads the immediate parent's initial opacity, not a grandparent's.
        EXPECT_EQ(svg_get_dom_presentation_property(element("explicit"), "opacity", false,
            buffer, sizeof(buffer)), nullptr);
        ASSERT_TRUE(element("middle")->set_attribute("opacity", "0.25"));
        radiant_recascade_document(document);
        ASSERT_NE(svg_get_dom_presentation_property(element("explicit"), "opacity", false,
            buffer, sizeof(buffer)), nullptr);
        EXPECT_NEAR(atof(buffer), 0.25, 0.0001);
        ASSERT_TRUE(element("middle")->remove_attribute("opacity"));
        radiant_recascade_document(document);
    }
}

TEST_F(DynamicLayoutTest, AbsolutePercentageMathUsesTheFinalContainingHeight) {
    load("<!doctype html><style>body{margin:0}#cb{position:relative;width:400px}"
         "#filler{height:160px}.abs{position:absolute;top:0;width:80px}"
         "#image{height:calc(100% + 40px)}#half{height:calc(50% + 20px)}"
         "#variable{--part:50%;font-size:20px;height:calc(var(--part) + 2em)}"
         "#limited{height:calc(100% + 40px);max-height:180px}"
         "#fixed{height:40px}#percent{height:100%}</style><div id='cb'><div id='filler'></div>"
         R"HTML(<img id="image" class="abs" src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='80' height='80'/%3E">)HTML"
         "<div id='half' class='abs'></div><div id='variable' class='abs'></div>"
         "<div id='limited' class='abs'></div><div id='fixed' class='abs'></div>"
         "<div id='percent' class='abs'></div></div>");
    for (float height : {160.0f, 240.0f, 160.0f}) {
        ASSERT_TRUE(element("filler")->set_attribute("style", height == 240.0f
            ? "height:240px" : "height:160px"));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        EXPECT_NEAR(element("cb")->height, height, 0.02f);
        EXPECT_NEAR(element("image")->height, height + 40.0f, 0.02f);
        EXPECT_NEAR(element("half")->height, height * 0.5f + 20.0f, 0.02f);
        EXPECT_NEAR(element("variable")->height, height * 0.5f + 40.0f, 0.02f);
        EXPECT_NEAR(element("limited")->height, 180.0f, 0.02f);
        EXPECT_NEAR(element("fixed")->height, 40.0f, 0.02f);
        EXPECT_NEAR(element("percent")->height, height, 0.02f);
    }
    LayoutContext context;
    layout_init(&context, document, &ui);
    EXPECT_NEAR(layout_resolve_percentage_preferred_size(&context,
        element("image"), false, 80.0f), 120.0f, 0.02f);
    EXPECT_NEAR(element("image")->height, 200.0f, 0.02f);
    EXPECT_TRUE(isnan(layout_resolve_percentage_preferred_size(&context,
        element("fixed"), false, 80.0f)));
    layout_cleanup(&context);
}

TEST_F(DynamicLayoutTest, NestedFlexRatioHeightUsesThePreferredWidth) {
    load(R"HTML(<!doctype html><style>body{margin:0;font:16px Arial}
        #form{display:flex;width:500px;gap:12px}#field{width:240px;height:44px;flex:none}
        #button{display:flex;align-items:center;padding:16px 20px;line-height:16px}
        #wrapper{display:flex;overflow:clip}#icon{width:16px;aspect-ratio:1;flex:none;display:flex}
        #copy{width:100px;height:16px;flex:none}</style><div id="form"><div id="field"></div>
        <div id="button"><div id="wrapper"><div id="icon"><svg width="100%" height="100%"
        viewBox="0 0 16 16"><rect width="16" height="16"/></svg></div></div><div id="copy"></div></div></div>)HTML");
    for (float width : {16.0f, 24.0f, 16.0f}) {
        ASSERT_TRUE(element("icon")->set_attribute("style", width == 24.0f
            ? "width:24px" : "width:16px"));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        EXPECT_NEAR(element("icon")->width, width, 0.02f);
        EXPECT_NEAR(element("icon")->height, width, 0.02f);
        EXPECT_NEAR(element("button")->height, width + 32.0f, 0.02f);
        EXPECT_NEAR(element("form")->height, width + 32.0f, 0.02f);
    }
    LayoutContext context;
    layout_init(&context, document, &ui);
    for (float available : {80.0f, 160.0f, 80.0f}) {
        EXPECT_NEAR(calculate_max_content_height(&context, element("icon"),
            available, true, false), 16.0f, 0.02f);
        EXPECT_NEAR(element("icon")->height, 16.0f, 0.02f);
        EXPECT_NEAR(element("button")->height, 48.0f, 0.02f);
    }
    layout_cleanup(&context);
    ASSERT_TRUE(element("icon")->set_attribute("style", "width:32px;aspect-ratio:2"));
    radiant_recascade_document(document);
    layout_html_doc(&ui, document, false);
    EXPECT_NEAR(element("icon")->height, 16.0f, 0.02f);
    EXPECT_NEAR(element("button")->height, 48.0f, 0.02f);
}

TEST_F(DynamicLayoutTest, WrappedFlexMarginsKeepTheAllocatedCrossSize) {
    load("<!doctype html><style>body{margin:0}*{box-sizing:border-box}"
         "#outer{display:flex;width:300px}#wrap{display:flex;flex-wrap:wrap;"
         "align-content:center;align-items:center;width:100%;padding:10px}"
         ".item{width:100%;margin-bottom:20px}.fill{height:40px}"
         "</style><div id='outer'><div id='wrap'>"
         "<div id='one' class='item'><div class='fill'></div></div>"
         "<div id='two' class='item'><div class='fill'></div></div>"
         "<div id='three' class='item'><div class='fill'></div></div></div></div>");
    const struct { const char* style; float margin; } cases[] = {
        {"margin-bottom:20px", 20.0f}, {"margin-bottom:10%", 28.0f},
        {"margin-bottom:-10px", -10.0f}, {"margin-bottom:20px", 20.0f}
    };
    for (const auto& test : cases) {
        const char* style = test.style;
        float margin = test.margin;
        SCOPED_TRACE(style);
        for (const char* id : {"one", "two", "three"})
            ASSERT_TRUE(element(id)->set_attribute("style", style));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        float height = 20.0f + 3.0f * (40.0f + margin);
        EXPECT_NEAR(element("wrap")->height, height, 0.02f);
        EXPECT_NEAR(element("one")->y, 10.0f, 0.02f);
        EXPECT_NEAR(element("two")->y, 50.0f + margin, 0.02f);
        EXPECT_NEAR(element("three")->y, 90.0f + 2.0f * margin, 0.02f);
        for (const char* id : {"one", "two", "three"}) {
            SCOPED_TRACE(id);
            DomElement* child = element(id);
            ASSERT_NE(child->fi, nullptr);
            EXPECT_NEAR(child->height, 40.0f, 0.02f);
            EXPECT_NEAR(child->fi->hypothetical_cross_size, 40.0f, 0.02f);
            EXPECT_NEAR(child->fi->hypothetical_outer_cross_size, 40.0f + margin, 0.02f);
        }
        LayoutContext context = {};
        layout_init(&context, document, &ui);
        EXPECT_NEAR(calculate_max_content_height(&context, element("wrap"), 280.0f, false, true),
                    height, 0.02f);
        EXPECT_NEAR(element("one")->y, 10.0f, 0.02f);
        layout_cleanup(&context);
    }
}

TEST_F(DynamicLayoutTest, NestedFlexIntrinsicWidthIncludesDeferredGaps) {
    load("<!doctype html><style>body{margin:0}#outer{display:flex;flex-direction:column;"
         "align-items:center;width:500px}#column{display:flex;flex-direction:column}"
         "#row{display:flex;flex-wrap:wrap;gap:var(--g);--g:16px}"
         ".item{width:100px;height:40px}</style><div id='outer'><div id='column'>"
         "<div id='row'><div id='one' class='item'></div>"
         "<div id='two' class='item'></div></div></div></div>");
    EXPECT_NEAR(element("column")->width, 216.0f, 0.02f);
    EXPECT_NEAR(element("row")->height, 40.0f, 0.02f);
    EXPECT_NEAR(element("two")->y, 0.0f, 0.02f);
    const struct { const char* style; float gap; } cases[] = {
        {"--g:24px",24.0f}, {"gap:calc(6px + 10px)",16.0f},
        {"font-size:20px;gap:.8em",16.0f}, {"--g:16px",16.0f}
    };
    for (const auto& test : cases) {
        SCOPED_TRACE(test.style);
        ASSERT_TRUE(element("row")->set_attribute("style", test.style));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        float width = 200.0f + test.gap;
        EXPECT_NEAR(element("column")->width, width, 0.02f);
        EXPECT_NEAR(element("row")->height, 40.0f, 0.02f);
        EXPECT_NEAR(element("two")->x, 100.0f + test.gap, 0.02f);
        LayoutContext context = {};
        layout_init(&context, document, &ui);
        LayoutFlexStyleInfo facts = layout_flex_declared_style_info(&context, element("row"));
        EXPECT_NEAR(facts.column_gap, test.gap, 0.02f);
        EXPECT_NEAR(facts.row_gap, test.gap, 0.02f);
        layout_cleanup(&context);
    }
}

TEST_F(DynamicLayoutTest, StaticOpacityContextOwnsEscapingAbsolutePaint) {
    load("<!doctype html><style>body{margin:0}#lead{height:200px}#fade{opacity:0}"
         "#child{position:absolute;top:0;left:0;width:100px;height:80px}"
         "#relative{position:relative;height:40px}#local{position:absolute;width:20px;height:20px}"
         "</style><div id='lead'></div><div id='fade'><div id='middle'>"
         "<div id='child'></div></div></div><div id='relative'><div id='local'></div></div>");
    auto contains = [](ArrayList* list, DomElement* child) {
        if (list) for (int i = 0; i < list->length; i++)
            if (list->data[i] == static_cast<View*>(child)) return true;
        return false;
    };
    for (const char* style : {"opacity:0", "opacity:.5", "opacity:1", "opacity:0"}) {
        SCOPED_TRACE(style);
        ASSERT_TRUE(element("fade")->set_attribute("style", style));
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        ViewBlock* body = find_containing_block(lam::view_as_block(element("child")), CSS_VALUE_ABSOLUTE);
        ASSERT_NE(body, nullptr);
        bool grouped = element("fade")->inl()->opacity < 1.0f;
        ArrayList* fade = radiant_stack_collect_positioned_children(lam::view_as_block(element("fade")), nullptr);
        ArrayList* outer = radiant_stack_collect_positioned_children(body, nullptr);
        ArrayList* local = radiant_stack_collect_positioned_children(lam::view_as_block(element("relative")), nullptr);
        EXPECT_EQ(contains(fade, element("child")), grouped);
        EXPECT_EQ(contains(outer, element("child")), !grouped);
        // paint ownership follows the real context; positioning still uses the relative containing block.
        EXPECT_TRUE(contains(outer, element("local")));
        EXPECT_FALSE(contains(local, element("local")));
        EXPECT_EQ(find_containing_block(lam::view_as_block(element("local")), CSS_VALUE_ABSOLUTE),
            lam::view_as_block(element("relative")));
        EXPECT_EQ(hit_at(5.0f,element("relative")->y + 5.0f),element("local"));
        EXPECT_NEAR(element("child")->x, 0.0f, 0.02f);
        EXPECT_NEAR(element("child")->y, 0.0f, 0.02f);
        if (fade) arraylist_free(fade);
        if (outer) arraylist_free(outer);
        if (local) arraylist_free(local);
    }
}

TEST_F(DynamicLayoutTest, RootMinimumHeightSurvivesSelfCollapsingChildren) {
    load("<!doctype html><html id='root'><style>html{min-height:100%}"
         "body{margin:0;overflow-y:scroll;overflow-x:hidden}"
         "#stage{position:absolute;top:0;left:0;width:100%;height:100vh;background:lime}"
         "</style><body id='body'><div id='stage'></div></body></html>");
    struct State { const char* style; float height; };
    const State states[] = {
        {"min-height:100%",800.0f}, {"min-height:320px",320.0f},
        {"min-height:calc(100vh - 100px);max-height:600px",700.0f},
        {"min-height:0",0.0f},
        {"min-height:100%;box-sizing:border-box;padding:10px;border:4px solid black",800.0f},
        {"min-height:100%",800.0f}
    };
    for (const State& state : states) {
        SCOPED_TRACE(state.style);
        ASSERT_TRUE(element("root")->set_attribute("style",state.style));
        radiant_recascade_document(document);
        layout_html_doc(&ui,document,false);
        EXPECT_NEAR(element("root")->height,state.height,.01f);
        EXPECT_FLOAT_EQ(element("body")->height,0.0f);
        EXPECT_FLOAT_EQ(element("stage")->height,800.0f);
    }
    ASSERT_TRUE(element("root")->set_attribute("style","min-height:0"));
    ASSERT_TRUE(element("body")->set_attribute("style","margin:10px 0 20px"));
    radiant_recascade_document(document);
    layout_html_doc(&ui,document,false);
    EXPECT_FLOAT_EQ(element("root")->height,20.0f);
    EXPECT_FLOAT_EQ(element("body")->y,10.0f);
}

TEST_F(DynamicLayoutTest, BodyViewportOverflowDoesNotClipItsOwnBox) {
    load("<!doctype html><html id='root'><style>html{min-height:100%}body{margin:0;position:relative}"
         "#stage{position:absolute;top:20px;left:20px;width:80px;height:60px;background:lime}"
         "</style><body id='body' style='overflow:scroll'><div id='stage'></div></body></html>");
    struct State { const char* root; const char* body; bool clips; CssEnum viewport; };
    const State states[] = {
        {"","overflow:scroll",false,CSS_VALUE_SCROLL},
        {"overflow:hidden","overflow:scroll",true,CSS_VALUE_HIDDEN},
        {"","overflow:scroll;contain:layout",true,CSS_VALUE_AUTO},
        {"contain:style","overflow:scroll",true,CSS_VALUE_AUTO},
        {"","overflow:hidden",false,CSS_VALUE_HIDDEN},
        {"","overflow:visible",false,CSS_VALUE_AUTO},
        {"","overflow:scroll",false,CSS_VALUE_SCROLL}
    };
    for (const State& state : states) {
        SCOPED_TRACE(state.root);
        SCOPED_TRACE(state.body);
        ASSERT_TRUE(element("root")->set_attribute("style",state.root));
        ASSERT_TRUE(element("body")->set_attribute("style",state.body));
        radiant_recascade_document(document);
        layout_html_doc(&ui,document,false);
        ViewBlock* body = lam::view_require_block(element("body"));
        Bound clip = {};
        EXPECT_EQ(layout_block_overflow_clip(body,&clip),state.clips);
        EXPECT_EQ(layout_block_clips_overflow_axis(body,true),state.clips);
        EXPECT_EQ(layout_block_clips_overflow_axis(body,false),state.clips);
        CssEnum x,y;
        layout_viewport_overflow(document,&x,&y);
        EXPECT_EQ(x,state.viewport); EXPECT_EQ(y,state.viewport);
        EXPECT_FLOAT_EQ(body->height,0.0f);
    }
}

TEST_F(DynamicLayoutTest, FlexAssignedGridHeightRetainsTracksAndPercentageChildren) {
    load("<!doctype html><style>html,body{margin:0}"
         "#outer{display:flex;flex-direction:column;width:300px;height:400px}"
         "#grid{display:grid;flex:1;min-height:0;grid-template-columns:1fr 1fr;align-items:center}"
         "#tile{height:80px}#percent{height:50%}#footer{height:40px;flex:none}"
         "</style><div id='outer'><div id='grid'><div id='tile'></div>"
         "<div id='percent'></div></div><div id='footer'></div></div>");
    struct State { const char* height; float grid_height; };
    const State states[] = {{"height:400px",360.0f},{"height:600px",560.0f},
                            {"height:auto",80.0f},{"height:auto;min-height:400px",360.0f},
                            {"height:400px",360.0f}};
    for (const State& state : states) {
        SCOPED_TRACE(state.height);
        ASSERT_TRUE(element("outer")->set_attribute("style",state.height));
        radiant_recascade_document(document);
        layout_html_doc(&ui,document,false);
        EXPECT_FLOAT_EQ(element("grid")->height,state.grid_height);
        EXPECT_FLOAT_EQ(element("tile")->y,(state.grid_height - 80.0f) / 2.0f);
        EXPECT_FLOAT_EQ(element("percent")->height,state.grid_height / 2.0f);
        EXPECT_FLOAT_EQ(element("percent")->y,state.grid_height / 4.0f);
        EXPECT_FLOAT_EQ(element("footer")->y,state.grid_height);
    }
}

TEST_F(DynamicLayoutTest, StaticItemZIndexKeepsNativeHitOrderAcrossFormattingChanges) {
    load("<!doctype html><style>body{margin:0}"
         "#stage{position:relative;isolation:isolate;width:160px;height:100px}"
         "#back,#front{width:80px;height:80px;flex:none}"
         "#back{position:relative;z-index:1}#front{z-index:2}"
         "#stage.flex{display:flex}#stage.flex #front{margin-left:-80px}"
         "#stage.grid{display:grid}#stage.grid>div{grid-area:1/1}"
         "#stage.block #front{margin-top:-80px}"
         "</style><div id='stage' class='flex'><div id='back'></div><div id='front'></div></div>");
    for (const char* mode : {"flex","grid","block","flex"}) {
        SCOPED_TRACE(mode);
        ASSERT_TRUE(element("stage")->set_attribute("class",mode));
        radiant_recascade_document(document);
        layout_html_doc(&ui,document,false);
        EXPECT_EQ(hit_at(40.0f,40.0f),
            element(strcmp(mode,"block") == 0 ? "back" : "front"));
        EXPECT_EQ(element("front")->positionp()->position,CSS_VALUE_STATIC);
    }
}

TEST_F(DynamicLayoutTest, NestedZeroLayersRetainReverseHitsAndAncestorClips) {
    load("<!doctype html><style>body{margin:0}#stage{position:relative;width:160px;height:120px}"
         "#wallpaper{position:absolute;inset:0}"
         "#front{position:relative;width:100px;height:80px}"
         "</style><div id='stage'><div id='wrap'><span><div id='wallpaper'></div></span>"
         "<div id='front'></div></div></div>");
    for (const char* style : {"","overflow:hidden;height:40px","opacity:.5",""}) {
        SCOPED_TRACE(style);
        ASSERT_TRUE(element("wrap")->set_attribute("style",style));
        radiant_recascade_document(document);
        layout_html_doc(&ui,document,false);
        EXPECT_EQ(hit_at(40.0f,20.0f),element("front"));
        EXPECT_EQ(hit_at(40.0f,60.0f),element(strstr(style,"overflow") ? "wallpaper" : "front"));
    }
}

TEST_F(DynamicLayoutTest, OversizedRoundedInsetKeepsLabelHitsBeforeAndAfterTransforms) {
    load("<!doctype html><style>body{margin:0}"
         "#button{position:absolute;left:80px;top:60px;width:180px;height:40px;"
         "display:flex;align-items:center;justify-content:center;font:20px Arial;"
         "background:black;color:white;clip-path:inset(0 -1% 0 0 round 500px)}"
         "</style><div id='button'><span id='label'>MMMM</span></div>");
    struct State { const char* style; float x,y; };
    const State states[] = {
        {"clip-path:inset(0 -1% 0 0 round 500px)",170.0f,80.0f},
        {"clip-path:inset(0 -1% 0 0 round 20px)",170.0f,80.0f},
        {"clip-path:inset(0 -1% 0 0 round 500px);transform-origin:0 0;"
         "transform:translate(25px,30px) scale(1.25)",217.5f,115.0f},
        {"clip-path:inset(0 -1% 0 0 round 500px)",170.0f,80.0f}
    };
    for (const State& state : states) {
        SCOPED_TRACE(state.style);
        ASSERT_TRUE(element("button")->set_attribute("style",state.style));
        radiant_recascade_document(document);
        layout_html_doc(&ui,document,false);
        DomNode* hit = hit_at(state.x,state.y);
        EXPECT_TRUE(hit == element("label") || (hit && hit->parent == element("label")));
    }
}

TEST_F(DynamicLayoutTest, OmittedFlexBasisRetainsContentAcrossLiveShorthandChanges) {
    load("<!doctype html><style>body{margin:0}#column{display:flex;flex-direction:column;width:200px}"
         "#item{display:flex;flex-direction:column;overflow:hidden;padding:20px;flex:1}"
         "#content{height:300px}#after{height:40px}</style>"
         "<div id='column'><div id='item'><div id='content'></div></div></div><div id='after'></div>");
    struct State { const char* style; float height; bool percent; };
    const State states[] = {{"flex:1",340.0f,true},{"flex:1 1 0px",40.0f,false},
        {"flex:var(--f);--f:1 1",340.0f,true},{"flex:0 0",340.0f,true},
        {"flex:1 1 0",40.0f,false},{"flex:1 1 0%",340.0f,true}};
    for (const State& state : states) {
        SCOPED_TRACE(state.style);
        ASSERT_TRUE(element("item")->set_attribute("style",state.style));
        radiant_recascade_document(document);
        layout_html_doc(&ui,document,false);
        EXPECT_FLOAT_EQ(element("item")->height,state.height);
        EXPECT_FLOAT_EQ(element("after")->y,state.height);
        ASSERT_NE(element("item")->flex_item(),nullptr);
        EXPECT_EQ(element("item")->flex_item()->flex_basis_is_percent,state.percent);
    }
}

TEST_F(DynamicLayoutTest, ButtonCentersWrappedTextAndBlockChildTogether) {
    load("<!doctype html><style>body{margin:0}"
         ".row{display:block;box-sizing:border-box;width:168px;margin:0;text-align:left;"
         "font:16px/24px monospace;padding:8px 10px;border:2px solid green}"
         ".row small{display:block;font:inherit}.tall{min-height:124px}</style>"
         "<div class='row' id='reference'>Pachypodium brevicaule"
         "<small id='reference-family'>Apocynaceae</small></div>"
         "<button class='row' id='auto'>Pachypodium brevicaule"
         "<small id='auto-family'>Apocynaceae</small></button>"
         "<button class='row tall' id='tall'>Pachypodium brevicaule"
         "<small id='tall-family'>Apocynaceae</small></button>");

    DomElement* reference = element("reference");
    ASSERT_NE(reference, nullptr);
    const TextRect* reference_title = lam::view_require<RDT_VIEW_TEXT>(reference->first_child)->rect;
    ASSERT_NE(reference_title, nullptr);
    ASSERT_NE(reference_title->next, nullptr);
    DomElement* reference_family = element("reference-family");
    ASSERT_NE(reference_family, nullptr);

    struct ButtonCase { const char* id; const char* family; };
    for (const auto& [id, family_id] : {ButtonCase{"auto", "auto-family"},
                                        ButtonCase{"tall", "tall-family"}}) {
        SCOPED_TRACE(id);
        DomElement* button = element(id);
        ASSERT_NE(button, nullptr);
        const TextRect* title = lam::view_require<RDT_VIEW_TEXT>(button->first_child)->rect;
        ASSERT_NE(title, nullptr);
        ASSERT_NE(title->next, nullptr);
        DomElement* family = element(family_id);
        ASSERT_NE(family, nullptr);
        float offset = (button->height - reference->height) / 2.0f;
        EXPECT_NEAR(title->y, reference_title->y + offset, 0.1f);
        EXPECT_NEAR(title->next->y, reference_title->next->y + offset, 0.1f);
        EXPECT_NEAR(family->y, reference_family->y + offset, 0.1f);
        DomNode* hit = hit_at(button->x + title->x + title->width / 2.0f,
                              button->y + title->y + title->height / 2.0f);
        while (hit && hit != button) hit = hit->parent;
        EXPECT_EQ(hit, button);
    }
}

TEST_F(DynamicLayoutTest, InlineButtonWhitespaceStaysInsideItsAtomicContext) {
    load("<!doctype html><style>body{margin:0}#host{display:inline-block;font:16px/16px Arial;"
         "padding:5.6px 3.2px 4.8px;border-right:1px solid;box-sizing:border-box}"
         "span,input,button{display:inline-block;box-sizing:border-box}"
         "#icon{width:38.5px;height:28px;margin-right:8px;vertical-align:middle}"
         "input{font:inherit;line-height:26px;width:224px;margin:2px 8px 2px 0;"
         "padding:6.4px 8px 4.8px;border:0;vertical-align:middle}"
         "button{font:inherit;line-height:26px;white-space:nowrap;padding:6.4px 12px 5.6px;"
         "border:1px solid;margin:0 3.2px 7px 0;vertical-align:baseline}"
         "#plain{display:inline}</style><div id='host'><div id='row'>"
         "<span id='icon'></span>\n<input id='field'>\n<button id='button'>\n GO\n </button>"
         "<span id='plain'></span></div></div>");
    for (const char* display : {"display:inline", "display:inline-block", "display:inline-flex", "display:inline"}) {
        SCOPED_TRACE(display);
        ASSERT_TRUE(element("button")->set_attribute("style",display));
        radiant_recascade_document(document);
        EXPECT_TRUE(layout_intrinsic_element_is_atomic_inline(element("button")));
        EXPECT_FALSE(layout_intrinsic_element_is_atomic_inline(element("plain")));
        layout_html_doc(&ui,document,false);
        EXPECT_NEAR(element("button")->y,0.0f,0.01f);
        EXPECT_NEAR(element("row")->height,47.0f,0.01f);
        EXPECT_GT(element("button")->x,element("field")->x);
    }
}

TEST_F(DynamicLayoutTest, IntrinsicInlineSeparatorsCrossTransparentWrappers) {
    load("<!doctype html><style>body{margin:0;font-family:Arial}"
         "section{width:1000px;display:flex;flex-direction:column;align-items:center}"
         "h1{margin:0;width:max-content;max-width:100%;font-size:120px;font-weight:400;"
         "letter-spacing:-.07em;line-height:108px}"
         "i{font-style:normal;display:inline-block;overflow-wrap:anywhere;max-width:100%}"
         "</style><section><h1 id='reference'>Built for Finance</h1>"
         "<h1 id='leading'><span><i>Built</i></span><span> <i>for</i></span>"
         "<span> <i>Finance</i></span></h1>"
         "<h1 id='trailing'><span><i>Built</i> </span><span><i>for</i> </span>"
         "<span><i>Finance</i></span></h1>"
         "<h1 id='duplicates'><span><i>Built</i> </span><span> <i>for</i> </span>"
         "<span> <i>Finance</i></span></h1>"
         "<h1 id='atomic'><i> Built </i> <i> for </i> <i> Finance </i></h1>"
         "<h1 id='comments'>Built<!-- --> <!-- -->for<!-- --> <!-- -->Finance</h1>"
         "<h1 id='trailing-comments'>Built <!-- -->for <!-- -->Finance</h1></section>");
    for (const char* id : {"leading", "trailing", "duplicates", "atomic", "comments", "trailing-comments"}) {
        SCOPED_TRACE(id);
        ASSERT_NE(element(id), nullptr);
        EXPECT_NEAR(element(id)->width, element("reference")->width, 0.25f);
        EXPECT_FLOAT_EQ(element(id)->height, 108.0f);
    }
}

TEST_F(DynamicLayoutTest, ColumnGrowRetainsIndefinitePercentageHeightUntilParentIsDefinite) {
    load("<!doctype html><style>body{margin:0}#outer,#inner{display:flex;flex-direction:column}"
         "#inner{flex-grow:1;min-height:0}#fixed{height:100px;flex-shrink:0}"
         "#percent{height:100%;flex-shrink:0}#content{height:20px}</style>"
         "<div id='outer'><div id='inner'><div id='fixed'></div>"
         "<div id='percent'><div id='content'></div></div></div></div>");
    struct State { const char* style; float inner_height; float percentage_height; };
    const State states[] = {{"height:auto",120.0f,20.0f},
        {"height:400px",400.0f,400.0f},{"height:auto",120.0f,20.0f}};
    for (const State& state : states) {
        SCOPED_TRACE(state.style);
        ASSERT_TRUE(element("outer")->set_attribute("style",state.style));
        radiant_recascade_document(document);
        layout_html_doc(&ui,document,false);
        EXPECT_FLOAT_EQ(element("inner")->height,state.inner_height);
        EXPECT_FLOAT_EQ(element("percent")->height,state.percentage_height);
    }
}

TEST_F(DynamicLayoutTest, ColumnGrowAutomaticMinimumOmitsCyclicPercentageHeight) {
    load("<!doctype html><style>body{margin:0}#outer,#inner{display:flex;flex-direction:column}"
         "#inner{flex-grow:1}#fixed{height:100px;flex-shrink:0}"
         "#percent{height:100%;flex-shrink:0}#content{height:20px}</style>"
         "<div id='outer'><div id='inner'><div id='fixed'></div>"
         "<div id='percent'><div id='content'></div></div></div></div>");
    struct State {
        const char* style; const char* item_style;
        float inner_height; float percentage_height;
    };
    const State states[] = {{"height:auto","",120.0f,20.0f},
        {"height:400px","",400.0f,400.0f},{"height:auto","",120.0f,20.0f},
        {"height:300px","",300.0f,300.0f},
        {"height:100px","height:400px",120.0f,120.0f},
        {"height:100px","height:400px;overflow:clip",120.0f,120.0f},
        {"height:100px","height:400px;min-height:0",100.0f,100.0f},
        {"height:100px","height:400px;overflow:auto",100.0f,100.0f},
        {"height:100px","height:400px;overflow:hidden",100.0f,100.0f},
        {"height:100px","height:400px;max-height:110px",110.0f,110.0f},
        {"height:100px","height:400px;min-height:140px",140.0f,140.0f},
        {"height:auto","",120.0f,20.0f}};
    for (const State& state : states) {
        SCOPED_TRACE(state.style);
        SCOPED_TRACE(state.item_style);
        ASSERT_TRUE(element("outer")->set_attribute("style",state.style));
        ASSERT_TRUE(element("inner")->set_attribute("style",state.item_style));
        radiant_recascade_document(document);
        layout_html_doc(&ui,document,false);
        EXPECT_FLOAT_EQ(element("inner")->height,state.inner_height);
        EXPECT_FLOAT_EQ(element("percent")->height,state.percentage_height);
    }
    for (bool empty : {true, false, true}) {
        SCOPED_TRACE(empty);
        ASSERT_TRUE(element("outer")->set_attribute("style","height:100px"));
        ASSERT_TRUE(element("inner")->set_attribute("style","height:400px"));
        ASSERT_TRUE(element("fixed")->set_attribute("style",empty ? "height:0" : "height:100px"));
        ASSERT_TRUE(element("content")->set_attribute("style",empty ? "height:0" : "height:20px"));
        radiant_recascade_document(document);
        layout_html_doc(&ui,document,false);
        EXPECT_FLOAT_EQ(element("inner")->height,empty ? 100.0f : 120.0f);
        EXPECT_FLOAT_EQ(element("percent")->height,element("inner")->height);
    }
}

TEST_F(DynamicLayoutTest, RatioDependentAutomaticCrossMinimumRetainsContent) {
    load("<!doctype html><style>body{margin:0}#outer{display:flex;align-items:flex-start;"
         "width:400px;height:400px}#item{flex:none;aspect-ratio:1}"
         "#content{display:inline-block;width:200px;height:200px}</style>"
         "<div id='outer'><div id='item'><span id='content'></span></div></div>");
    struct State { const char* height; const char* width; float cross_height; float cross_width; };
    const State states[] = {
        {"","",204.0f,200.0f}, {"min-height:0","min-width:0",100.0f,100.0f},
        {"overflow:auto","overflow:auto",100.0f,100.0f},
        {"overflow:hidden","overflow:hidden",100.0f,100.0f},
        {"overflow:clip","overflow:clip",204.0f,200.0f},
        {"max-height:150px","max-width:150px",150.0f,150.0f},
        {"min-height:40px","min-width:40px",100.0f,100.0f},
        {"","",204.0f,200.0f}
    };
    for (bool horizontal : {true, false}) for (const State& state : states) {
        SCOPED_TRACE(horizontal);
        SCOPED_TRACE(horizontal ? state.height : state.width);
        ASSERT_TRUE(element("outer")->set_attribute("style",
            horizontal ? "flex-direction:row" : "flex-direction:column"));
        char style[160];
        snprintf(style, sizeof(style), "%s;%s",
            horizontal ? "width:100px" : "height:100px",
            horizontal ? state.height : state.width);
        ASSERT_TRUE(element("item")->set_attribute("style",style));
        radiant_recascade_document(document);
        layout_html_doc(&ui,document,false);
        SCOPED_TRACE(::testing::Message() << "hypothetical=" << element("item")->fi->hypothetical_cross_size
            << "intrinsic_min_width=" << element("item")->fi->intrinsic_width.min_content);
        EXPECT_FLOAT_EQ(horizontal ? element("item")->height : element("item")->width,
            horizontal ? state.cross_height : state.cross_width);
        EXPECT_FLOAT_EQ(horizontal ? element("item")->width : element("item")->height,100.0f);
    }
}

TEST_F(DynamicLayoutTest, RatioAutoHeightClipIsNonScrollingInFlowAndPositionedBoxes) {
    load("<!doctype html><style>body{margin:0}#outer{position:relative;width:400px;height:400px}"
         "#item{width:100px;aspect-ratio:1}#content{display:inline-block;width:200px;height:200px}"
         "</style><div id='outer'><div id='item'><span id='content'></span></div></div>");
    struct State { const char* overflow; float height; };
    const State states[] = {{"visible",204.0f},{"clip",204.0f},
        {"hidden",100.0f},{"auto",100.0f},{"clip",204.0f}};
    for (bool positioned : {false,true}) for (const State& state : states) {
        SCOPED_TRACE(positioned);
        SCOPED_TRACE(state.overflow);
        char style[160];
        snprintf(style,sizeof(style),"overflow:%s;%s",state.overflow,
            positioned ? "position:absolute;top:0;left:0" : "");
        ASSERT_TRUE(element("item")->set_attribute("style",style));
        radiant_recascade_document(document);
        layout_html_doc(&ui,document,false);
        EXPECT_FLOAT_EQ(element("item")->width,100.0f);
        EXPECT_FLOAT_EQ(element("item")->height,state.height);
    }
}

TEST_F(DynamicLayoutTest, RatioFlexHeightSeparatesPercentageBasisFromNaturalExtent) {
    load("<!doctype html><style>body{margin:0}#outer{display:flex;align-items:flex-start}"
         ".item{display:flex;flex:none;width:32px;aspect-ratio:2}"
         "#column{flex-direction:column}.fixed{width:1px;height:40px;flex-shrink:1;min-height:0}"
         "</style><div id='outer'><div id='percentage' class='item'>"
         "<svg width='100%' height='100%' viewBox='0 0 16 16'><rect width='16' height='16'/></svg></div>"
         "<div id='row' class='item'><div class='fixed'></div></div>"
         "<div id='column' class='item'><div class='fixed'></div></div></div>");
    EXPECT_FLOAT_EQ(element("percentage")->height,16.0f);
    EXPECT_FLOAT_EQ(element("row")->height,40.0f);
    EXPECT_FLOAT_EQ(element("column")->height,40.0f);
}

TEST_F(DynamicLayoutTest, ExplicitFlexBasesUseTheirAuthoredSizingBoxInBothAxes) {
    load("<!doctype html><style>body{margin:0}#outer{display:flex;width:400px;height:400px}"
         "#item{flex:0 0 100px;min-width:0;min-height:0;padding:10px;border:2px solid}"
         "</style><div id='outer'><div id='item'></div></div>");
    struct Basis { const char* text; float size; };
    const Basis bases[] = {{"100px",100.0f},{"50%",200.0f}};
    for (bool horizontal : {true,false}) for (bool border_box : {false,true})
        for (const Basis& basis : bases) {
            SCOPED_TRACE(horizontal);
            SCOPED_TRACE(border_box);
            SCOPED_TRACE(basis.text);
            ASSERT_TRUE(element("outer")->set_attribute("style",
                horizontal ? "flex-direction:row" : "flex-direction:column"));
            char style[96];
            snprintf(style,sizeof(style),"box-sizing:%s;flex-basis:%s",
                border_box ? "border-box" : "content-box",basis.text);
            ASSERT_TRUE(element("item")->set_attribute("style",style));
            radiant_recascade_document(document);
            layout_html_doc(&ui,document,false);
            EXPECT_FLOAT_EQ(horizontal ? element("item")->width : element("item")->height,
                basis.size + (border_box ? 0.0f : 24.0f));
        }
}

TEST_F(DynamicLayoutTest, IntrinsicRatioFlexBasesRetainCrossAxisMinMaxTransfers) {
    load("<!doctype html><style>body{margin:0}#column{display:flex;flex-direction:column;"
         "align-items:start;width:0}#square{aspect-ratio:1;flex:0 0 auto;min-height:0;min-width:100px}"
         ".row{display:flex}.ratio{aspect-ratio:2;flex:0 0 auto}"
         "#minimum{min-height:50px;min-width:0}#maximum{max-height:50px}"
         "#content{width:200px}</style><div id='column'><div id='square'>\n </div></div>"
         "<div class='row'><div id='minimum' class='ratio'></div></div>"
         "<div class='row'><div id='maximum' class='ratio'><div id='content'></div></div></div>");
    for (const char* basis : {"flex-basis:auto","flex-basis:content"}) {
        SCOPED_TRACE(basis);
        ASSERT_TRUE(element("square")->set_attribute("style",basis));
        radiant_recascade_document(document);
        layout_html_doc(&ui,document,false);
        EXPECT_FLOAT_EQ(element("square")->width,100.0f);
        EXPECT_FLOAT_EQ(element("square")->height,100.0f);
        for (const char* id : {"minimum","maximum"}) {
            SCOPED_TRACE(id);
            EXPECT_FLOAT_EQ(element(id)->width,100.0f);
            EXPECT_FLOAT_EQ(element(id)->height,50.0f);
        }
    }
}

TEST_F(DynamicLayoutTest, GridAssignedFlexHeightRemainsTheAbsoluteChildPercentageBasis) {
    load("<!doctype html><style>*{box-sizing:border-box}body{margin:0}"
         "#grid{display:grid;width:800px;grid-template-columns:1fr 1fr;gap:8px}"
         "#card{position:relative;display:flex;aspect-ratio:16/9;padding:24px;overflow:hidden}"
         "#image{position:absolute;left:0;top:0;width:100%;height:100%}"
         "#content{position:relative;font:18px/18px Arial}</style>"
         "<div id='grid'><div id='card'><div id='image'></div><div id='content'>card</div></div></div>");
    for (const char* alignment : {"flex-start", "center", "flex-end", "stretch", "flex-start"}) {
        SCOPED_TRACE(alignment);
        StrBuf* style = strbuf_new();
        strbuf_append_str(style, "align-items:");
        strbuf_append_str(style, alignment);
        ASSERT_TRUE(element("card")->set_attribute("style", style->str));
        strbuf_free(style);
        radiant_recascade_document(document);
        layout_html_doc(&ui, document, false);
        EXPECT_NEAR(element("card")->width, 396.0f, 0.01f);
        EXPECT_NEAR(element("card")->height, 222.75f, 0.01f);
        EXPECT_NEAR(element("image")->width, element("card")->width, 0.01f);
        EXPECT_NEAR(element("image")->height, element("card")->height, 0.01f);
        EXPECT_FLOAT_EQ(element("image")->y, 0.0f);
    }
}

TEST_F(DynamicLayoutTest, FramesetDragSurvivesReflowAndTracksNewDefinitions) {
    load("<!doctype html><frameset id='set' cols='300,*' border='8'><frame id='left'>"
         "<frameset id='inner' rows='100,*'><frame id='top'><frame id='bottom'></frameset></frameset>");
    auto* set = lam::view_require_block(element("set"));
    auto* inner = lam::view_require_block(element("inner"));
    FramesetDrag drag = {};
    ASSERT_TRUE(layout_frameset_hit(set, {304, 40}, &drag));
    EXPECT_TRUE(layout_frameset_resize(set, drag, 50, 20));
    ASSERT_TRUE(layout_frameset_hit(inner, {5, 103}, &drag));
    EXPECT_TRUE(layout_frameset_resize(inner, drag, 0, -30));
    layout_html_doc(&ui, document, true);
    EXPECT_FLOAT_EQ(element("left")->width, 350);
    EXPECT_FLOAT_EQ(inner->x, 358);
    EXPECT_FLOAT_EQ(inner->width, 842);
    EXPECT_FLOAT_EQ(element("top")->height, 70);
    EXPECT_FLOAT_EQ(element("bottom")->y, 78);
    EXPECT_FLOAT_EQ(element("bottom")->height, 722);
    ASSERT_TRUE(set->set_attribute("cols", "200,*"));
    layout_html_doc(&ui, document, false);
    EXPECT_FLOAT_EQ(inner->x, 208);
    EXPECT_FLOAT_EQ(element("top")->height, 70);
}

TEST_F(DynamicLayoutTest, FramesetNoresizeLocksOnlyTouchingEdges) {
    load("<!doctype html><frameset id='set' cols='100,200,*' border='8'><frame>"
         "<frameset id='inner' cols='60,*'><frame noresize><frame></frameset>"
         "<frameset id='bare' rows='50,*' frameborder='0'><frame><frame id='last'></frameset></frameset>");
    auto* set = lam::view_require_block(element("set"));
    FramesetDrag drag = {};
    EXPECT_FALSE(layout_frameset_hit(set, {104, 20}, &drag));
    EXPECT_FALSE(layout_frameset_hit(lam::view_require_block(element("inner")), {64, 20}, &drag));
    EXPECT_TRUE(layout_frameset_hit(set, {312, 20}, &drag));
    EXPECT_FALSE(layout_frameset_hit(lam::view_require_block(element("bare")), {20, 54}, &drag));
    EXPECT_FLOAT_EQ(element("last")->y, 50);
}

TEST_F(DynamicLayoutTest, AutomaticColumnMinimumPreservesNestedFlexBases) {
    load("<!doctype html><style>body{margin:0}"
         "div{display:flex;position:relative;box-sizing:border-box}"
         "#root{position:absolute;width:100px;min-height:100px;max-height:500px;flex-direction:column}"
         "#column{min-height:100px;max-height:500px;flex-grow:1;flex-direction:column}"
         "#basis{flex-basis:200px;flex-grow:1}#fixed{height:100px}</style>"
         "<div id='root'><div id='column'><div id='basis'><div id='content'></div></div>"
         "<div id='fixed'></div></div></div>");
    struct State { const char* root_style; const char* item_style; bool content; float height, basis, fixed; };
    const State states[] = {
        {"","",false,300.0f,200.0f,100.0f},
        {"height:400px","",false,400.0f,300.0f,100.0f},
        {"min-height:400px","",false,400.0f,300.0f,100.0f},
        {"max-height:250px","",false,250.0f,166.6667f,83.3333f},
        {"min-height:0;max-height:none","",false,300.0f,200.0f,100.0f},
        {"","",false,300.0f,200.0f,100.0f},
        {"","",true,500.0f,400.0f,100.0f},
        {"","min-height:0",true,300.0f,200.0f,100.0f},
        {"","flex-grow:0;min-height:0",true,300.0f,200.0f,100.0f},
        {"","overflow:hidden",true,300.0f,200.0f,100.0f},
        {"","min-height:0;flex-basis:0px",true,100.0f,0.0f,100.0f},
        {"","min-height:0;flex-basis:0%",true,500.0f,400.0f,100.0f},
        {"","min-height:0;box-sizing:content-box;padding:10px;border:2px solid",true,324.0f,224.0f,100.0f}
    };
    for (const State& state : states) {
        SCOPED_TRACE(state.root_style);
        SCOPED_TRACE(state.item_style);
        SCOPED_TRACE(state.content);
        ASSERT_TRUE(element("root")->set_attribute("style",state.root_style));
        ASSERT_TRUE(element("basis")->set_attribute("style",state.item_style));
        ASSERT_TRUE(element("content")->set_attribute("style",state.content ? "height:400px" : "height:0"));
        radiant_recascade_document(document);
        layout_html_doc(&ui,document,false);
        EXPECT_NEAR(element("root")->height,state.height,0.01f);
        EXPECT_NEAR(element("column")->height,state.height,0.01f);
        EXPECT_NEAR(element("basis")->height,state.basis,0.01f);
        EXPECT_NEAR(element("fixed")->height,state.fixed,0.01f);
    }
}

TEST_F(DynamicLayoutTest, LiftedPositionedChildrenPaintBeforeTheirAncestorOutline) {
    load("<!doctype html><style>body{margin:0}"
         "#wrapper{position:relative;left:20px;top:30px;width:200px;height:200px;overflow:hidden}"
         "#parent{position:absolute;left:40px;top:40px;width:60px;height:35px;outline:4px solid red}"
         "#child{position:absolute;left:-5px;top:-5px;width:70px;height:45px;background:blue}"
         "#negative{position:absolute;z-index:-1;width:10px;height:10px;background:green}"
         "#positive{position:absolute;z-index:1;width:10px;height:10px;background:black}"
         "</style><div id='wrapper'><div id='parent'><div id='negative'></div><div id='child'></div>"
         "<div id='positive'></div></div></div>");
    struct Order : RenderContext {
        ViewBlock* parent;
        ViewBlock* child;
        ViewBlock* negative;
        ViewBlock* positive;
        int sequence = 0, child_paint = 0, outline_paint = 0;
        int negative_paint = 0, positive_paint = 0, parent_visits = 0;
    } order = {};
    order.parent = lam::view_as_block(element("parent"));
    order.child = lam::view_as_block(element("child"));
    order.negative = lam::view_as_block(element("negative"));
    order.positive = lam::view_as_block(element("positive"));
    RenderBackend backend = {};
    backend.ctx = lam::up(&order);
    backend.render_bound = [](RenderContext* base, ViewBlock* view, float, float) {
        Order* order = static_cast<Order*>(base);
        int step = ++order->sequence;
        if (view == order->child) order->child_paint = step;
        if (view == order->negative) order->negative_paint = step;
        if (view == order->positive) order->positive_paint = step;
    };
    backend.render_outline = [](RenderContext* base, ViewBlock* view, float x, float y) {
        Order* order = static_cast<Order*>(base);
        if (view != order->parent) return;
        EXPECT_FLOAT_EQ(x, 60.0f);
        EXPECT_FLOAT_EQ(y, 70.0f);
        EXPECT_EQ(order->outline_paint, 0);
        order->outline_paint = ++order->sequence;
    };
    backend.visit_element = [](RenderContext* base, ViewElement* view, float, float) {
        Order* order = static_cast<Order*>(base);
        if (view == order->parent) order->parent_visits++;
    };
    RenderWalkState state = {};
    state.ui_context = lam::up(&ui);
    render_walk_view_one(&backend, &state, document->view_tree->root);
    EXPECT_GT(order.negative_paint, 0);
    EXPECT_LT(order.negative_paint, order.child_paint);
    EXPECT_LT(order.child_paint, order.outline_paint);
    EXPECT_LT(order.outline_paint, order.positive_paint);
    EXPECT_EQ(order.parent_visits, 1);
    EXPECT_EQ(hit_at(80.0f,90.0f), element("child"));
}
