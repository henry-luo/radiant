#include "test/radiant_render_test_utils.hpp"
#include "radiant/radiant.hpp"
#include "radiant/layout.hpp"
#include "radiant/tagged.hpp"
#include "radiant/render_metrics.hpp"
#include "lib/memtrack.h"
#include "lib/file.h"
#include "lambda/io/image_io.h"
#include <stdlib.h>

class RenderFrameTest : public ::testing::Test {
protected:
    RenderExportSession session = {};
    RenderOutputTarget target = {};
    UiContext* ui = nullptr;
    DomDocument* doc = nullptr;
    void SetUp() override {
        rdt_engine_init(0);
        render_output_target_init(&target, RENDER_OUTPUT_SCREEN, nullptr);
    }
    void load(const char* html, int width = 160, int height = 120) {
        ASSERT_TRUE(render_export_session_begin_source(&session, html, width, height, false));
        ui = session.ui_context;
        doc = ui->document;
        ASSERT_NE(doc->state, nullptr);
        ASSERT_NE(ui->surface, nullptr);
    }
    void load_inline_paint(const char* source) {
        // the 12px advance fixes the sampling positions independently of platform fonts.
        const char prefix[] = "<!doctype html><style>"
            "@font-face{font-family:Ahem;src:url('test/layout/data/font/Ahem.ttf')}"
            "body{margin:0;background:white;font:12px/40px Ahem;color:transparent}b,i{font:inherit}";
        lam::Temp<char> html(mem_join2(prefix, sizeof(prefix) - 1, source, strlen(source), MEM_CAT_RENDER));
        ASSERT_TRUE(html);
        load(html.get(), 160, 160);
    }
    void TearDown() override {
        if (ui) render_export_session_end(&session);
        rdt_engine_term();
    }
    int render() {
        doc_state_mark_dirty(doc->state);
        return render_output_render_view_tree_to_target(ui, doc->view_tree, &target);
    }
};

TEST_F(RenderFrameTest, FramesetPaintsVisibleDividersIncludingNestedRows) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><frameset cols='60,*' border='8' bordercolor='#00ff00'>"
        "<frame noresize><frameset rows='40,*'><frame><frame></frameset></frameset>"));
    ASSERT_EQ(render(), 0);
    test_radiant_expect_surface_pixel(ui->surface, 65, 20, 0, 255, 0);
    test_radiant_expect_surface_pixel(ui->surface, 80, 45, 0, 255, 0);
}

TEST_F(RenderFrameTest, SvgMaskReferencesUseRegionModeAndOwnerGeometry) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><body style='margin:0;background:white'>"
        "<svg width='0' height='0' style='position:absolute'><defs>"
        "<mask id='cut' maskContentUnits='objectBoundingBox' x='0' width='75%'>"
        "<rect width='1' height='1' fill='white'/><rect width='.25' height='1' fill='black'/>"
        "</mask></defs></svg>"
        "<div style='width:100px;height:40px;mask-image:url(#cut);mask-size:5px;mask-position:20px'>"
        "<div style='height:40px;background:red'></div></div>"
        "<div style='width:100px;height:40px;mask-image:url(#cut);mask-mode:alpha;background:blue'></div>"
        "<div style='width:100px;height:40px;mask-image:url(#missing);background:blue'></div>"));
    for (unsigned pass = 0; pass < 2; pass++) {
        ASSERT_EQ(render(), 0);
        test_radiant_expect_surface_pixel(ui->surface, 10, 20, 255, 255, 255);
        test_radiant_expect_surface_pixel(ui->surface, 50, 20, 255, 0, 0);
        test_radiant_expect_surface_pixel(ui->surface, 90, 20, 255, 255, 255);
        test_radiant_expect_surface_pixel(ui->surface, 10, 60, 0, 0, 255);
        test_radiant_expect_surface_pixel(ui->surface, 90, 60, 255, 255, 255);
        test_radiant_expect_surface_pixel(ui->surface, 50, 100, 255, 255, 255);
    }
}

TEST_F(RenderFrameTest, ExternalMaskUsesReferencedElementAndUserUnits) {
    ASSERT_EQ(file_ensure_dir("temp"), 0);
    ASSERT_EQ(write_text_file_atomic("temp/frame-mask.svg",
        "<svg xmlns='http://www.w3.org/2000/svg' width='100' height='40'>"
        "<mask id='reveal' mask-type='alpha'><rect x='30' width='40' height='40' fill='black'/></mask>"
        "<rect width='100' height='40' fill='white'/></svg>"), 0);
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><body style='margin:0;background:white'>"
        "<div style='width:100px;height:40px;mask:url(temp/frame-mask.svg#reveal);background:red'></div>"));
    ASSERT_EQ(render(), 0);
    test_radiant_expect_surface_pixel(ui->surface, 10, 20, 255, 255, 255);
    test_radiant_expect_surface_pixel(ui->surface, 50, 20, 255, 0, 0);
    test_radiant_expect_surface_pixel(ui->surface, 90, 20, 255, 255, 255);
}

TEST_F(RenderFrameTest, BlockRubyBackgroundIncludesOpeningFragmentBeforeReading) {
    ASSERT_NO_FATAL_FAILURE(load_inline_paint(
        "div{columns:3;column-gap:8px;height:32px;column-fill:auto;font:16px/1 Ahem}"
        "ruby{display:block ruby;background:cyan}rt{font:8px/1 Ahem}</style>"
        "<div>A<ruby>X<rt>Y</rt></ruby>B</div>"
        "<div>A<ruby style='ruby-position:under'>X<rt>Y</rt></ruby>B</div>"));
    ASSERT_EQ(render(), 0);
    // only a reading above the base leaves a gap for a break inside the block.
    test_radiant_expect_surface_pixel(ui->surface, 32, 12, 255, 255, 255);
    test_radiant_expect_surface_pixel(ui->surface, 32, 20, 0, 255, 255);
    test_radiant_expect_surface_pixel(ui->surface, 52, 20, 255, 255, 255);
    test_radiant_expect_surface_pixel(ui->surface, 88, 20, 0, 255, 255);
    test_radiant_expect_surface_pixel(ui->surface, 88, 28, 255, 255, 255);
    test_radiant_expect_surface_pixel(ui->surface, 32, 52, 255, 255, 255);
    test_radiant_expect_surface_pixel(ui->surface, 88, 52, 0, 255, 255);
}

TEST_F(RenderFrameTest, InlineBackgroundFollowsNestedBaseAndWrappedText) {
    ASSERT_NO_FATAL_FAILURE(load_inline_paint("span{background:red}</style>"
        "<span><ruby>AA<rt>xx</rt></ruby></span><br><span><b>AAAA<br>AA</b></span>"));
    ASSERT_EQ(render(), 0);
    // the reading sits above the base and the shorter last line leaves a white tail.
    test_radiant_expect_surface_pixel(ui->surface, 10, 2, 255, 255, 255);
    test_radiant_expect_surface_pixel(ui->surface, 10, 20, 255, 0, 0);
    test_radiant_expect_surface_pixel(ui->surface, 36, 60, 255, 0, 0);
    test_radiant_expect_surface_pixel(ui->surface, 10, 100, 255, 0, 0);
    test_radiant_expect_surface_pixel(ui->surface, 36, 100, 255, 255, 255);
    lam::Temp<char> svg(render_view_tree_to_svg(ui, doc->view_tree->root, 160, 160));
    ASSERT_TRUE(svg);
    EXPECT_NE(strstr(svg.get(), "fill=\"rgb(255,0,0)\""), nullptr);
}

TEST_F(RenderFrameTest, MixedInlinePaintsTranslucentBackgroundOnceBehindChildren) {
    ASSERT_NO_FATAL_FAILURE(load_inline_paint("span{background:rgba(255,0,0,.5)}b{background:blue}</style>"
        "<span>A<i>B</i><b>C</b>D</span>"));
    for (unsigned pass = 0; pass < 2; pass++) {
        ASSERT_EQ(render(), 0);
        for (int x : {5, 17, 41}) test_radiant_expect_surface_pixel(ui->surface, x, 20, 255, 127, 127);
        test_radiant_expect_surface_pixel(ui->surface, 29, 20, 0, 0, 255);
        test_radiant_expect_surface_pixel(ui->surface, 60, 20, 255, 255, 255);
    }
}

TEST_F(RenderFrameTest, NestedTextUsesOuterInlineDecorationBreak) {
    ASSERT_NO_FATAL_FAILURE(load_inline_paint("span{border:4px solid blue;background:red}</style>"
        "<div><span><b>AAAA<br>AA</b></span></div>"
        "<div><span style='box-decoration-break:clone'><b>AAAA<br>AA</b></span></div>"));
    ASSERT_EQ(render(), 0);
    // slice leaves the two cut edges open. Clone reserves the full border on each line.
    test_radiant_expect_surface_pixel(ui->surface, 1, 11, 0, 0, 255);
    test_radiant_expect_surface_pixel(ui->surface, 50, 20, 255, 0, 0);
    test_radiant_expect_surface_pixel(ui->surface, 2, 60, 255, 0, 0);
    test_radiant_expect_surface_pixel(ui->surface, 54, 100, 0, 0, 255);
    test_radiant_expect_surface_pixel(ui->surface, 2, 140, 0, 0, 255);
}

TEST_F(RenderFrameTest, TransparentSidesStillShapeASolidBorder) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><body style='margin:0;background:white'>"
        "<div style='width:0;height:0;border-left:30px solid transparent;"
        "border-right:30px solid transparent;border-bottom:50px solid red'></div>"));
    ASSERT_EQ(render(), 0);
    test_radiant_expect_surface_pixel(ui->surface, 4, 8, 255, 255, 255);
    test_radiant_expect_surface_pixel(ui->surface, 30, 20, 255, 0, 0);
    test_radiant_expect_surface_pixel(ui->surface, 55, 8, 255, 255, 255);
}

TEST_F(RenderFrameTest, InlineMaskClipsDescendantAndExports) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><body style='margin:0;background:white;font:40px/1 monospace'>"
        "<span style='mask-image:linear-gradient(to right,black 50%,transparent 50%)'>"
        "<b style='display:inline-block;width:100px;height:40px;background:red'></b></span>"));
    ASSERT_EQ(render(), 0);
    test_radiant_expect_surface_pixel(ui->surface, 20, 20, 255, 0, 0);
    test_radiant_expect_surface_pixel(ui->surface, 80, 20, 255, 255, 255);
    lam::Temp<char> svg(render_view_tree_to_svg(ui, doc->view_tree->root, 160, 120));
    ASSERT_TRUE(svg);
    EXPECT_NE(strstr(svg.get(), "data:image/png"), nullptr);
}

TEST_F(RenderFrameTest, WrappedInlineMaskSlicesOrClonesAtEachLine) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><style>body{margin:0;background:white;font:20px/30px monospace}"
        "span{mask-image:linear-gradient(to right,black 50%,transparent 50%)}"
        "b{display:inline-block;width:100px;height:26px;vertical-align:top;background:red}</style>"
        "<div><span><b></b><br><b></b></span></div>"
        "<div><span style='box-decoration-break:clone'><b></b><br><b></b></span></div>"));
    for (unsigned pass = 0; pass < 2; pass++) {
        ASSERT_EQ(render(), 0);
        test_radiant_expect_surface_pixel(ui->surface, 80, 10, 255, 0, 0);
        test_radiant_expect_surface_pixel(ui->surface, 20, 40, 255, 255, 255);
        for (auto y : {70, 100}) {
            test_radiant_expect_surface_pixel(ui->surface, 20, y, 255, 0, 0);
            test_radiant_expect_surface_pixel(ui->surface, 80, y, 255, 255, 255);
        }
    }
}

TEST_F(RenderFrameTest, CountsOverflowScopeOnce) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><body style='margin:0'>"
        "<div id='clip' style='width:100px;height:80px;border-radius:24px;overflow:hidden'>"
        "<div style='width:140px;height:120px;background:red'></div></div>"));
    RenderProfiler profiler = {};
    RasterRenderContext context;
    RenderFrameScope frame(&context, ui, doc->view_tree, &profiler);
    // a full document walks ordinary blocks twice (background and foreground).
    ViewBlock* owner = lam::view_as_block(dom_find_element_by_id(doc->root, "clip"));
    ASSERT_NE(owner, nullptr);
    render_block_paint_children(&context, owner);
    ASSERT_TRUE(dl_validate(frame.list(), nullptr));
    unsigned pushes = 0, pops = 0;
    DisplayListCursor cursor(frame.list());
    while (const DisplayItem* item = cursor.next()) {
        if (item->op == DL_PUSH_CLIP) pushes++;
        if (item->op == DL_POP_CLIP) pops++;
    }
    EXPECT_GT(pushes, 0u);
    EXPECT_EQ(pushes, pops);
    EXPECT_EQ(profiler.overflow_clip_count, 1) << "clip pushes " << pushes;
}

TEST_F(RenderFrameTest, ReplayAfterTileFailure) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><body style='margin:0;background:white'>"
        "<div style='width:80px;height:80px;background:red'></div>"));
    for (unsigned i = 0; i < 4; i++) ASSERT_EQ(render(), 0);
    test_radiant_expect_surface_pixel(ui->surface, 40, 40, 255, 0, 0);
    // a failed allocation during replay must leave the frame retryable.
    memtrack_fault_inject(2);
    int status = render();
    memtrack_fault_clear();
    if (status == 0) {
        EXPECT_FALSE(ui->render_failed);
        test_radiant_expect_surface_pixel(ui->surface, 40, 40, 255, 0, 0);
    } else {
        EXPECT_TRUE(ui->render_failed);
        EXPECT_TRUE(doc->state->is_dirty);
    }
    ASSERT_EQ(render(), 0);
    EXPECT_FALSE(ui->render_failed);
    test_radiant_expect_surface_pixel(ui->surface, 40, 40, 255, 0, 0);
}

TEST_F(RenderFrameTest, RemovedSvgDoesNotPreventReuse) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><body style='margin:0'>"
        "<svg xmlns='http://www.w3.org/2000/svg' width='50' height='50' id='icon'>"
        "<rect width='50' height='50' fill='red'/></svg>"));
    ASSERT_EQ(render(), 0);
    test_radiant_expect_surface_pixel(ui->surface, 20, 20, 255, 0, 0);
    ASSERT_TRUE(render_svg_layers_pending(doc));
    DomElement* svg = dom_find_element_by_id(doc->root, "icon");
    ASSERT_NE(svg, nullptr);
    ASSERT_TRUE(svg->parent->as_element()->remove_child(svg));
    radiant_recascade_document(doc);
    layout_html_doc(ui, doc, false);
    for (unsigned i = 0; i < 4; i++) ASSERT_EQ(render(), 0);
    test_radiant_expect_surface_pixel(ui->surface, 20, 20, 255, 255, 255);
    RenderPipelineMetrics counters;
    RenderPipelineMetricsScope measurement(&counters);
    ASSERT_EQ(render(), 0);
    EXPECT_FALSE(render_svg_layers_pending(doc));
    EXPECT_EQ(counters.full_frame_reuses, 1u);
}

TEST_F(RenderFrameTest, FailedPoolAndGridAllocationsUnwind) {
    RenderPool pool = {};
    memtrack_fault_inject(0);
    pool.init(2);
    memtrack_fault_clear();
    EXPECT_EQ(pool.thread_count, 0);
    TileJob job = {};
    EXPECT_FALSE(pool.dispatch(&job, 1));
    pool.destroy();

    TileGrid grid = {};
    memtrack_fault_inject(1);
    grid.init(512, 384, 1);
    memtrack_fault_clear();
    EXPECT_EQ(grid.total, 0);
    EXPECT_EQ(grid.tiles.get(), nullptr);
    EXPECT_EQ(grid.pixel_slab.get(), nullptr);
    grid.destroy();
}

TEST_F(RenderFrameTest, WorkerRejectsMissingRecordingAndAcceptsNextJob) {
    RenderPool pool = {};
    pool.init(2);
    ASSERT_GT(pool.thread_count, 0);
    TileJob job = {};
    EXPECT_FALSE(pool.dispatch(&job, 1));
    bool ran = false;
    job.work = [](void* context) { *(bool*)context = true; };
    job.work_context = &ran;
    EXPECT_TRUE(pool.dispatch(&job, 1));
    EXPECT_TRUE(ran);
    pool.destroy();
}

TEST_F(RenderFrameTest, BlurAtTileCornerAndDirtyRepaintMatchSerial) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><style>html,body{margin:0;background:white}</style>"
        "<div style='position:absolute;left:257px;top:257px;width:40px;height:40px;"
        "background:red;filter:blur(5px) blur(3px)'></div>", 512, 384));
    ImageSurface* serial = image_surface_create(512, 384);
    ASSERT_NE(serial, nullptr);
    memset(serial->pixels, 255, (size_t)serial->height * serial->pitch);
    {
        RenderProfiler profiler = {};
        RasterRenderContext context;
        RenderFrameScope frame(&context, ui, doc->view_tree, &profiler);
        render_raster_view_tree(&context, doc->view_tree);
        test_radiant_replay_surface(frame.list(), serial, 0);
    }
    EXPECT_LT(((uint8_t*)serial->pixels)[255 * serial->pitch + 255 * 4 + 1], 255);
    auto compare = [&] {
        test_radiant_expect_pixels_equal((const uint32_t*)ui->surface->pixels,
            (const uint32_t*)serial->pixels, 512 * 384);
    };
    EXPECT_EQ(render(), 0);
    compare();
    dirty_mark_surface_rect(&doc->state->dirty_tracker, 252, 252, 8, 8);
    doc_state_request_region_repaint(doc->state);
    EXPECT_FALSE(doc->state->is_dirty);
    EXPECT_TRUE(dirty_has_regions(&doc->state->dirty_tracker));
    EXPECT_EQ(render_output_render_view_tree_to_target(ui, doc->view_tree, &target), 0);
    compare();
    image_surface_destroy(serial);
}

TEST_F(RenderFrameTest, StripBoundaryMatchesCompletePng) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><style>html,body{margin:0;background:white}</style>"
        "<div style='position:absolute;left:20px;top:4097px;width:40px;height:40px;"
        "background:red;filter:blur(8px)'></div>", 96, 4200));
    ASSERT_EQ(render(), 0);
    const char* path = "temp/render-frame-strip.png";
    render_output_target_init(&target, RENDER_OUTPUT_TILED_PNG, path);
    target.width = 96;
    target.height = 4200;
    ASSERT_EQ(render(), 0);
    int width, height, channels;
    unsigned char* pixels = image_load(path, &width, &height, &channels, 4);
    ASSERT_NE(pixels, nullptr);
    EXPECT_EQ(width, 96);
    EXPECT_EQ(height, 4200);
    if (width == 96 && height == 4200) {
        EXPECT_LT(pixels[(4095 * width + 40) * 4 + 1], 255);
        test_radiant_expect_pixels_equal((const uint32_t*)pixels,
            (const uint32_t*)ui->surface->pixels, 96 * 4200);
    }
    image_free(pixels);
}

TEST_F(RenderFrameTest, SvgMixedColorBorderRetainsFourDashedStrokes) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><body style='margin:0'>"
        "<div style='width:100px;height:40px;border:6px dashed red;border-bottom-color:blue'></div>"));
    lam::Temp<char> svg(render_view_tree_to_svg(ui, doc->view_tree->root, 160, 120));
    ASSERT_NE(svg.get(), nullptr);
    EXPECT_NE(strstr(svg.get(), "stroke=\"rgb(0,0,255)\""), nullptr);
    unsigned dashes = 0;
    for (const char* p = svg.get(); (p = strstr(p, "stroke-dasharray=")); p++) dashes++;
    EXPECT_EQ(dashes, 4u);
}

TEST_F(RenderFrameTest, VerticalGlyphShadowsKeepContextualRuns) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><meta charset='utf-8'><body style='margin:0'>"
        "<section style='font:22px/1.65 serif;letter-spacing:0.3px;text-align:justify;"
        "width:420px;writing-mode:vertical-rl;height:340px;"
        "text-shadow:1px 1px red,2px 3px 4px blue'>שלום مرحبا</section>", 512, 384));
    EXPECT_EQ(render(), 0);
}

#ifdef __APPLE__
TEST_F(RenderFrameTest, VerticalColorGlyphShadowUsesTransformedAlpha) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><meta charset='utf-8'><body style='margin:0;background:white'>"
        "<section style='font:22px/1.65 serif;width:160px;writing-mode:vertical-rl;height:120px;"
        "text-shadow:-48px 0 red'>👩🏽‍🎨</section>"));
    ASSERT_EQ(render(), 0);
    // put the shadow outside the foreground so a missing layer cannot pass.
    bool shadow = false, foreground = false;
    for (unsigned row = 0; row < 40; row++) {
        const uint8_t* pixel = (const uint8_t*)ui->surface->pixels + row * ui->surface->pitch;
        for (unsigned col = 0; col < 160; col++, pixel += 4) {
            if (col >= 70 && col < 115 && pixel[0] > 200 && pixel[1] < 80 && pixel[2] < 80) shadow = true;
            if (col >= 120 && pixel[1] < 200) foreground = true;
        }
    }
    EXPECT_TRUE(shadow);
    EXPECT_TRUE(foreground);
}
#endif

TEST_F(RenderFrameTest, CollapsedTablePreservesFractionalDashPeriod) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><body style='margin:0;background:white'>"
        "<table style='border-collapse:collapse;margin:24px'><tr><td style='width:144px;"
        "height:56px;border:5px dashed red;border-bottom-color:blue'></td></tr></table>", 512, 384));
    lam::Temp<char> svg(render_view_tree_to_svg(ui, doc->view_tree->root, 512, 384));
    ASSERT_NE(svg.get(), nullptr);
    const char prefix[] = "stroke-dasharray=\"";
    const char* value = strstr(svg.get(), prefix);
    ASSERT_NE(value, nullptr);
    char* gap = nullptr;
    float dash = strtof(value + sizeof(prefix) - 1, &gap);
    // ten dashes and nine gaps must cover the full edge without accumulating drift.
    EXPECT_FLOAT_EQ(10.0f * dash + 9.0f * strtof(gap, nullptr), 151.0f);
}

TEST_F(RenderFrameTest, SvgRectangularClipsPreserveCoverageAgainstTheBackdrop) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><body style='margin:0'>"
        "<svg width='96' height='40'><defs>"
        "<clipPath id='outer'><path d='M48 0 H96 V40 H48 Z'/></clipPath>"
        "<clipPath id='inner'><rect x='52' y='4' width='40' height='32'/></clipPath></defs>"
        "<rect width='96' height='40' fill='#dbeafe'/>"
        "<rect x='13' y='9' width='22' height='22' rx='11' fill='#22c55e'/>"
        "<g clip-path='url(#outer)'><g clip-path='url(#inner)'>"
        "<rect x='61' y='9' width='22' height='22' rx='11' fill='#22c55e'/>"
        "<rect x='48' width='4' height='40' fill='red'/></g></g></svg>"));
    ASSERT_EQ(render(), 0);
    test_radiant_expect_surface_pixel(ui->surface, 24, 20, 34, 197, 94);
    for (size_t row = 0; row < 40; row++) {
        const uint8_t* bytes = (const uint8_t*)ui->surface->pixels + row * ui->surface->pitch;
        const uint32_t* pixels = (const uint32_t*)bytes;
        test_radiant_expect_pixels_equal(pixels, pixels + 48, 48);
    }
}

TEST_F(RenderFrameTest, TextareaExportsInitialLiveAndClearedValues) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><textarea id='field' placeholder='hint' "
        "style='width:180px;height:65px;font:16px monospace'>First &amp; second\nAnother line</textarea>",
        300, 150));
    DomElement* field = dom_find_element_by_id(doc->root, "field");
    ASSERT_NE(field, nullptr);
    lam::Temp<char> svg(render_view_tree_to_svg(ui, doc->view_tree->root, 300, 150));
    ASSERT_NE(svg.get(), nullptr);
    EXPECT_NE(strstr(svg.get(), "First &amp; second"), nullptr);
    EXPECT_NE(strstr(svg.get(), "Another line"), nullptr);
    tc_set_value(field, "edited", 6);
    svg.reset(render_view_tree_to_svg(ui, doc->view_tree->root, 300, 150));
    ASSERT_NE(svg.get(), nullptr);
    EXPECT_NE(strstr(svg.get(), "edited"), nullptr);
    EXPECT_EQ(strstr(svg.get(), "First"), nullptr);
    tc_set_value(field, "", 0);
    svg.reset(render_view_tree_to_svg(ui, doc->view_tree->root, 300, 150));
    ASSERT_NE(svg.get(), nullptr);
    EXPECT_NE(strstr(svg.get(), "hint"), nullptr);
    EXPECT_EQ(strstr(svg.get(), "edited"), nullptr);
    EXPECT_EQ(strstr(svg.get(), "First"), nullptr);
}

TEST_F(RenderFrameTest, AutoPngRestoresRootClipBetweenSvgExports) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><style>html{overflow:auto}body{margin:0}</style>"
        "<div style='height:360px;background:red'></div>"));
    ViewBlock* root = lam::view_as_block(doc->view_tree->root);
    ASSERT_TRUE(root && root->scroller && root->scroll()->has_clip);
    Bound clip = root->scroll()->clip;
    session.auto_height = true;
    ASSERT_EQ(render_export_session_to_svg(&session, "temp/render-frame-before.svg"), 0);
    ASSERT_EQ(render_export_session_to_png(&session, "temp/render-frame-auto.png"), 0);
    EXPECT_EQ(ui->surface->height, session.content_height);
    EXPECT_FLOAT_EQ(root->scroll()->clip.bottom, clip.bottom);
    EXPECT_FLOAT_EQ(root->scroll()->clip.right, clip.right);
    ASSERT_EQ(render_export_session_to_svg(&session, "temp/render-frame-after.svg"), 0);
    lam::Temp<char> before(read_text_file("temp/render-frame-before.svg"));
    lam::Temp<char> after(read_text_file("temp/render-frame-after.svg"));
    ASSERT_NE(before.get(), nullptr);
    ASSERT_NE(after.get(), nullptr);
    EXPECT_STREQ(before.get(), after.get());
}

TEST_F(RenderFrameTest, FailedFileFramePreservesOutputAndPendingDamage) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><body style='margin:0'>"
        "<div style='width:80px;height:80px;background:red'></div>"));
    ASSERT_EQ(render(), 0);
    const char* path = "temp/render-frame-retry.png";
    render_output_target_init(&target, RENDER_OUTPUT_PNG, path);
    ASSERT_EQ(write_text_file_atomic(path, "prior output"), 0);
    memtrack_fault_inject(0);
    int status = render();
    memtrack_fault_clear();
    EXPECT_NE(status, 0);
    EXPECT_TRUE(ui->render_failed);
    EXPECT_TRUE(doc->state->is_dirty);
    lam::Temp<char> before(read_text_file(path));
    ASSERT_NE(before.get(), nullptr);
    EXPECT_STREQ(before.get(), "prior output");

    RenderPipelineMetrics metrics;
    RenderPipelineMetricsScope measurement(&metrics);
    ASSERT_EQ(render_output_render_view_tree_to_target(ui, doc->view_tree, &target), 0);
    EXPECT_FALSE(ui->render_failed);
    EXPECT_FALSE(doc->state->is_dirty);
    EXPECT_EQ(metrics.full_frame_reuses, 0u);
    test_radiant_expect_surface_pixel(ui->surface, 40, 40, 255, 0, 0);
}

TEST_F(RenderFrameTest, PendingSvgSurvivesFailedRepaintUntilSuccessfulCapture) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><body style='margin:0'>"
        "<svg width='40' height='40'><rect width='40' height='40' fill='red'/></svg>"
        "<svg width='40' height='40'><rect width='40' height='40' fill='blue'/></svg>"));
    ASSERT_EQ(render(), 0);
    ASSERT_TRUE(render_svg_layers_pending(doc));
    memtrack_fault_inject(0);
    int status = render();
    memtrack_fault_clear();
    EXPECT_NE(status, 0);
    EXPECT_TRUE(render_svg_layers_pending(doc));
    ASSERT_EQ(render(), 0);
    EXPECT_FALSE(render_svg_layers_pending(doc));
    test_radiant_expect_surface_pixel(ui->surface, 20, 20, 255, 0, 0);
    test_radiant_expect_surface_pixel(ui->surface, 60, 20, 0, 0, 255);
}

TEST_F(RenderFrameTest, ScrollBoundsCacheIsLazyAndContainsBothAxes) {
    ASSERT_NO_FATAL_FAILURE(load("<!doctype html><body style='margin:0'>"
        "<div id='owner' style='position:relative;width:80px;height:40px'>"
        "<div style='position:absolute;left:-12.5px;top:5.5px;width:120px;height:60px'></div>"
        "<div style='position:fixed;width:300px;height:300px'></div></div>"));
    RenderProfiler profiler = {};
    RasterRenderContext context;
    RenderFrameScope frame(&context, ui, doc->view_tree, &profiler);
    ASSERT_EQ(frame.content_bounds, nullptr);
    ViewElement* owner = lam::view_require_element(dom_find_element_by_id(doc->root, "owner"));
    LayoutContentBounds bounds = layout_scrollable_content_bounds(owner, context.content_bounds_cache);
    ASSERT_NE(frame.content_bounds, nullptr);
    size_t count = hashmap_count(frame.content_bounds);
    EXPECT_GT(count, 0u);
    EXPECT_FLOAT_EQ(bounds.low.x, -12.5f);
    EXPECT_FLOAT_EQ(bounds.high.x, 107.5f);
    EXPECT_FLOAT_EQ(bounds.high.y, 65.5f);
    for (LayoutAxis axis : layout_axes()) {
        float low, high;
        layout_in_flow_content_bounds(owner, axis, true, &low, &high);
        LayoutContentBounds reused = layout_scrollable_content_bounds(owner, context.content_bounds_cache);
        EXPECT_FLOAT_EQ(low, reused.low[axis]);
        EXPECT_FLOAT_EQ(high, reused.high[axis]);
    }
    EXPECT_EQ(hashmap_count(frame.content_bounds), count);
}
