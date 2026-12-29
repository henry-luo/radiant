#include "test_native_provider.hpp"
#include "test_native_event_host.hpp"

static UiContext* observed_ui;
static DomDocument* observed_document;
static RdtEvent* observed_event;

static void dispatch(UiContext* ui, DomDocument* document, RdtEvent* event) {
    observed_ui = ui;
    observed_document = document;
    observed_event = event;
}

static bool focusable(DomNode*, bool programmatic) { return programmatic; }
static void change_focus(DomDocument* document, DomElement*) { observed_document = document; }

TEST(RadiantEventHostTest, DeliversBorrowedEventsOnlyToRegisteredController) {
    int marker = 0;
    auto* ui = reinterpret_cast<UiContext*>(&marker);
    auto* document = reinterpret_cast<DomDocument*>(&marker);
    auto* event = reinterpret_cast<RdtEvent*>(&marker);
    EXPECT_FALSE(radiant_event_host_dispatch(ui, document, event));
    EXPECT_FALSE(radiant_event_host_change_focus(document, nullptr));
    float x = 1, y = 1, width = 1, height = 1;
    EXPECT_FALSE(radiant_event_host_focused_caret_rect(ui, &x, &y, &width, &height));
    EXPECT_FLOAT_EQ(x + y + width + height, 0.0f);
    static const RadiantEventHostOps host = test_event_host(dispatch, focusable, change_focus);
    static const RadiantEventHostOps incomplete = [] {
        RadiantEventHostOps operations = host;
        operations.change_focus = nullptr;
        return operations;
    }();
    static const RadiantEventHostOps conflict = host;
    ASSERT_TRUE(expect_native_provider_registration(radiant_event_host_register,
                                                     &incomplete, &host, &conflict));
    EXPECT_FALSE(radiant_event_host_dispatch(ui, document, nullptr));
    ASSERT_TRUE(radiant_event_host_dispatch(ui, document, event));
    EXPECT_TRUE(radiant_event_host_composition(ui, event));
    EXPECT_TRUE(radiant_event_host_focused_caret_rect(ui, &x, &y, &width, &height));
    EXPECT_FALSE(radiant_event_host_focusable(nullptr, false));
    EXPECT_TRUE(radiant_event_host_focusable(nullptr, true));
    EXPECT_EQ(observed_ui, ui);
    EXPECT_EQ(observed_document, document);
    EXPECT_EQ(observed_event, event);
    observed_document = nullptr;
    EXPECT_TRUE(radiant_event_host_change_focus(document, nullptr));
    EXPECT_EQ(observed_document, document);
}
