// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/widget_bridge/widget_json.hpp"

#include "statusbar/test/test.hpp"

#include <limits>
#include <string>

using namespace statusbar::widget_bridge;

TEST(widget_json, writer_emits_flat_objects)
{
    std::string out;
    JsonWriter w{out};
    w.begin_object();
    w.field("op", "hello");
    w.field_hex64("entity", 0x70B3D5EDC2001234ULL);
    w.field("control", std::int64_t{42});
    w.field("live", true);
    w.field("value", 0.5);
    w.begin_array("values");
    w.element(1.0);
    w.element(-2.5);
    w.end_array();
    w.end_object();
    EXPECT_EQ(
        out, std::string{R"({"op":"hello","entity":"0x70b3d5edc2001234","control":42,"live":true,"value":0.5,"values":[1,-2.5]})"});
}

TEST(widget_json, writer_escapes_and_handles_nonfinite)
{
    std::string out;
    JsonWriter w{out};
    w.begin_object();
    w.field("name", "a\"b\\c\nd\te\x01");
    w.field("bad", std::numeric_limits<double>::quiet_NaN());
    w.end_object();
    EXPECT_EQ(out, std::string{R"({"name":"a\"b\\c\nd\te\u0001","bad":null})"});
}

TEST(widget_json, double_round_trips_17g)
{
    std::string out;
    JsonWriter w{out};
    w.begin_object();
    w.field("v", 0.1);
    w.end_object();
    auto const msg = json_scan(out);
    EXPECT_TRUE(msg.has_value());
    EXPECT_TRUE(msg->number_of("v") == 0.1);
}

TEST(widget_json, scans_the_subprotocol_shapes)
{
    auto const msg = json_scan(R"(  {"op":"set","entity":"0xABCDEF0102030405","control":7,"values":[0, 1.5, -3e2]} )");
    EXPECT_TRUE(msg.has_value());
    EXPECT_TRUE(msg->string_of("op") == "set");
    EXPECT_TRUE(msg->hex64_of("entity") == 0xABCDEF0102030405ULL);
    EXPECT_TRUE(msg->number_of("control") == 7.0);
    EXPECT_EQ(msg->array_key, std::string{"values"});
    EXPECT_EQ(msg->array_values.size(), 3U);
    EXPECT_TRUE(msg->array_values[2] == -300.0);

    auto const empty = json_scan("{}");
    EXPECT_TRUE(empty.has_value());
    EXPECT_TRUE(empty->fields.empty());

    auto const escaped = json_scan(R"({"s":"a\"\\\nAé"})");
    EXPECT_TRUE(escaped.has_value());
    EXPECT_TRUE(escaped->string_of("s") == "a\"\\\nA\xc3\xa9");

    auto const booleans = json_scan(R"({"a":true,"b":false,"c":null})");
    EXPECT_TRUE(booleans.has_value());
    EXPECT_TRUE(booleans->find("a")->bool_value);
    EXPECT_FALSE(booleans->find("b")->bool_value);
    EXPECT_TRUE(booleans->find("c")->kind == JsonMessage::Field::Kind::null);
}

TEST(widget_json, scans_multiple_and_string_arrays)
{
    // The widget-message shape: numeric options beside string labels.
    auto const msg = json_scan(R"({"op":"widget","options":[0,1,2],"labels":["OFF","LOW","HIGH"],"value":1})");
    EXPECT_TRUE(msg.has_value());
    EXPECT_EQ(msg->arrays.size(), 2U);
    EXPECT_EQ(msg->array_key, std::string{"options"});  // first array, back-compat
    EXPECT_EQ(msg->array_values.size(), 3U);
    auto const* labels = msg->array_of("labels");
    EXPECT_TRUE(labels != nullptr);
    EXPECT_TRUE((labels != nullptr) && (labels->strings.size() == 3) && (labels->strings[1] == "LOW"));
    auto const* options = msg->array_of("options");
    EXPECT_TRUE((options != nullptr) && (options->numbers.size() == 3) && options->strings.empty());

    auto const empty = json_scan(R"({"a":[],"b":[1]})");
    EXPECT_TRUE(empty.has_value());
    EXPECT_TRUE((empty->array_of("a") != nullptr) && empty->array_of("a")->numbers.empty());
}

TEST(widget_json, rejects_what_the_subprotocol_forbids)
{
    EXPECT_FALSE(json_scan("").has_value());
    EXPECT_FALSE(json_scan("[1,2]").has_value());
    EXPECT_FALSE(json_scan(R"({"a":{"b":1}})").has_value());  // nested object
    EXPECT_FALSE(json_scan(R"({"a":[1,"x"]})").has_value());  // mixed-type array
    EXPECT_FALSE(json_scan(R"({"a":["x",1]})").has_value());  // mixed-type array
    EXPECT_FALSE(json_scan(R"({"a":[[1]]})").has_value());    // nested array
    EXPECT_FALSE(json_scan(R"({"a":1)").has_value());         // unterminated
    EXPECT_FALSE(json_scan(R"({"a":1} extra)").has_value());  // trailing garbage
    EXPECT_FALSE(json_scan(R"({"a":tru})").has_value());      // bad literal
    EXPECT_FALSE(json_scan(R"({"a":"\q"})").has_value());     // bad escape
    EXPECT_FALSE(json_scan(R"({"a" 1})").has_value());        // missing colon
}

TEST(widget_json, a_number_no_double_holds_is_refused)
{
    EXPECT_FALSE(json_scan(R"({"a":1e999})").has_value());
    EXPECT_FALSE(json_scan(R"({"a":-1e999})").has_value());
    EXPECT_FALSE(json_scan(R"({"a":[0,1e999]})").has_value());
    EXPECT_FALSE(json_scan(R"({"a":1-2})").has_value());
    EXPECT_TRUE(json_scan(R"({"a":1e308})").has_value());
}

TEST(widget_json, a_u_escape_takes_four_hex_digits_and_nothing_else)
{
    auto const msg = json_scan(R"({"a":"\u0041\u00e9\u20AC"})");
    EXPECT_TRUE(msg.has_value());
    EXPECT_TRUE(msg->string_of("a") == "A\xC3\xA9\xE2\x82\xAC");
    EXPECT_FALSE(json_scan(R"({"a":"\u+041"})").has_value());
    EXPECT_FALSE(json_scan(R"({"a":"\u-041"})").has_value());
    EXPECT_FALSE(json_scan(R"({"a":"\u 041"})").has_value());
    EXPECT_FALSE(json_scan(R"({"a":"\u0x41"})").has_value());
    EXPECT_FALSE(json_scan(R"({"a":"\u00g1"})").has_value());
    EXPECT_FALSE(json_scan(R"({"a":"\u004"})").has_value());
}

TEST(widget_json, hex64_rejects_malformed)
{
    auto const msg = json_scan(R"({"a":"0x12g4","b":"1234","c":"0x","d":"0x00000000000000001"})");
    EXPECT_TRUE(msg.has_value());
    EXPECT_FALSE(msg->hex64_of("a").has_value());
    EXPECT_FALSE(msg->hex64_of("b").has_value());
    EXPECT_FALSE(msg->hex64_of("c").has_value());
    EXPECT_FALSE(msg->hex64_of("d").has_value());
    EXPECT_FALSE(msg->hex64_of("missing").has_value());
}

TEST(widget_json, a_whole_number_in_range_is_taken)
{
    EXPECT_EQ(whole_number(0.0, 0, 65535), std::optional<std::int64_t>{0});
    EXPECT_EQ(whole_number(-0.0, 0, 65535), std::optional<std::int64_t>{0});
    EXPECT_EQ(whole_number(65535.0, 0, 65535), std::optional<std::int64_t>{65535});
    EXPECT_EQ(whole_number(-1.0, -1, 10), std::optional<std::int64_t>{-1});
    EXPECT_EQ(whole_number(4294836224.0, 0, 4294836224), std::optional<std::int64_t>{4294836224});
    EXPECT_EQ(whole_number(9007199254740992.0, INT64_MIN, INT64_MAX), std::optional<std::int64_t>{WHOLE_NUMBER_LIMIT});
    EXPECT_EQ(whole_number(-9007199254740992.0, INT64_MIN, INT64_MAX), std::optional<std::int64_t>{-WHOLE_NUMBER_LIMIT});
}

TEST(widget_json, a_number_that_is_not_whole_or_not_in_range_is_not_taken)
{
    // 65536 is 0 in 16 bits, and 0.5 is 0 once it is cut.
    EXPECT_FALSE(whole_number(65536.0, 0, 65535).has_value());
    EXPECT_FALSE(whole_number(-1.0, 0, 65535).has_value());
    EXPECT_FALSE(whole_number(0.5, 0, 65535).has_value());
    EXPECT_FALSE(whole_number(-0.5, 0, 65535).has_value());
    EXPECT_FALSE(whole_number(65534.999, 0, 65535).has_value());
    // No integer type holds these: the cast is never made.
    EXPECT_FALSE(whole_number(1e30, 0, 65535).has_value());
    EXPECT_FALSE(whole_number(-1e30, 0, 65535).has_value());
    EXPECT_FALSE(whole_number(std::numeric_limits<double>::infinity(), 0, 65535).has_value());
    EXPECT_FALSE(whole_number(-std::numeric_limits<double>::infinity(), 0, 65535).has_value());
    EXPECT_FALSE(whole_number(std::numeric_limits<double>::quiet_NaN(), 0, 65535).has_value());
    // The widest range ends where a double stops holding every whole number.
    EXPECT_FALSE(whole_number(9007199254740994.0, INT64_MIN, INT64_MAX).has_value());
    EXPECT_FALSE(whole_number(9223372036854775808.0, INT64_MIN, INT64_MAX).has_value());
    EXPECT_FALSE(whole_number(-9223372036854775808.0, INT64_MIN, INT64_MAX).has_value());
    EXPECT_FALSE(whole_number(1e30, INT64_MIN, INT64_MAX).has_value());
    EXPECT_FALSE(whole_number(std::numeric_limits<double>::quiet_NaN(), INT64_MIN, INT64_MAX).has_value());
}

TEST(widget_json, whole_of_reads_a_field_as_a_whole_number_in_range)
{
    auto const msg = json_scan(R"({"control":7,"big":70000,"half":0.5,"huge":1e30,"name":"7","below":-1})");
    EXPECT_TRUE(msg.has_value());
    EXPECT_EQ(msg->whole_of("control", 0, 65535), std::optional<std::int64_t>{7});
    EXPECT_FALSE(msg->whole_of("big", 0, 65535).has_value());
    EXPECT_FALSE(msg->whole_of("half", 0, 65535).has_value());
    EXPECT_FALSE(msg->whole_of("huge", 0, 65535).has_value());
    EXPECT_FALSE(msg->whole_of("name", 0, 65535).has_value());
    EXPECT_FALSE(msg->whole_of("below", 0, 65535).has_value());
    EXPECT_FALSE(msg->whole_of("missing", 0, 65535).has_value());
    EXPECT_EQ(msg->whole_of("below", -1, 65535), std::optional<std::int64_t>{-1});
}

//
// Test Runner
//

TEST_MAIN(statusbar_widget_bridge, widget_json_test)
