#include "test_native_provider.hpp"
#include "radiant/speech_event_host.hpp"
#include "radiant/speech.hpp"
#include "test_native_input_document.hpp"
#include "lambda/io/mark_builder.hpp"

TEST(RadiantSpeechMarkup, UnicodeAttributesStayOutsideSpokenRanges) {
    NativeInputDocument doc;
    MarkBuilder builder(doc.input);
    Item sub = builder.element("sub").attr("alias", "常🎨&<\"").text("长").final();
    Item utterance = builder.element("speak").child(sub).text("尾").final();
    SpeechText text = {};
    ASSERT_TRUE(speech_text_from_markup(utterance, &text)) << text.error;
    EXPECT_STREQ(text.text->str, "<speak><sub alias=\"常🎨&amp;&lt;&quot;\">长</sub>尾</speak>");
    EXPECT_EQ(text.chars, 2u);
    // the supplementary character occupies two engine units in the alias.
    uint32_t first = strlen("<speak><sub alias=\"") + 3 + strlen("&amp;&lt;&quot;\">");
    ASSERT_EQ(text.units, first + strlen("x</sub>y</speak>"));
    for (uint32_t i = 0; i < first; i++) EXPECT_EQ(text.char_of[i], SPEECH_NO_CHAR);
    EXPECT_EQ(text.char_of[first], 0u);
    EXPECT_EQ(text.char_of[first + strlen("x</sub>")], 1u);
    speech_text_release(&text);
}

static DomElement* observed_target;
static uint64_t observed_token;
static const char* observed_type;
static int64_t observed_char_index;

static bool publish_speech_event(DomElement* target, uint64_t token, const char* type,
                                 const SpeechEventFields* fields) {
    observed_target = target;
    observed_token = token;
    observed_type = type;
    observed_char_index = fields->char_index;
    return true;
}

TEST(RadiantSpeechEventHostTest, MissingHostAndRegisteredPublication) {
    int marker = 0;
    auto* target = reinterpret_cast<DomElement*>(&marker);
    SpeechEventFields fields = {};
    fields.char_index = 42;
    EXPECT_FALSE(radiant_speech_event_publish(target, 7, "speechboundary", &fields));
    static const RadiantSpeechEventHostOps incomplete = {nullptr};
    static const RadiantSpeechEventHostOps host = {publish_speech_event};
    static const RadiantSpeechEventHostOps conflict = {publish_speech_event};
    ASSERT_TRUE(expect_native_provider_registration(radiant_speech_event_host_register,
                                                     &incomplete, &host, &conflict));
    EXPECT_TRUE(radiant_speech_event_publish(target, 7, "speechboundary", &fields));
    EXPECT_EQ(observed_target, target);
    EXPECT_EQ(observed_token, 7u);
    EXPECT_STREQ(observed_type, "speechboundary");
    EXPECT_EQ(observed_char_index, 42);
}
