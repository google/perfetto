/*
 * Copyright (C) 2023 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "perfetto/base/endian.h"
#include "perfetto/base/time.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/flags.h"
#include "perfetto/ext/base/temp_file.h"
#include "perfetto/public/abi/atomic.h"
#include "perfetto/public/abi/backend_type.h"
#include "perfetto/public/abi/data_source_abi.h"
#include "perfetto/public/abi/heap_buffer.h"
#include "perfetto/public/abi/pb_decoder_abi.h"
#include "perfetto/public/abi/producer_abi.h"
#include "perfetto/public/abi/tracing_session_abi.h"
#include "perfetto/public/abi/track_event_abi.h"
#include "perfetto/public/compiler.h"
#include "perfetto/public/data_source.h"
#include "perfetto/public/pb_decoder.h"
#include "perfetto/public/pb_msg.h"
#include "perfetto/public/pb_msg_writer.h"
#include "perfetto/public/pb_packed.h"
#include "perfetto/public/pb_utils.h"
#include "perfetto/public/producer.h"
#include "perfetto/public/protos/config/data_source_config.pzc.h"
#include "perfetto/public/protos/config/trace_config.pzc.h"
#include "perfetto/public/protos/config/track_event/track_event_config.pzc.h"
#include "perfetto/public/protos/trace/interned_data/interned_data.pzc.h"
#include "perfetto/public/protos/trace/test_event.pzc.h"
#include "perfetto/public/protos/trace/trace.pzc.h"
#include "perfetto/public/protos/trace/trace_packet.pzc.h"
#include "perfetto/public/protos/trace/track_event/counter_descriptor.pzc.h"
#include "perfetto/public/protos/trace/track_event/debug_annotation.pzc.h"
#include "perfetto/public/protos/trace/track_event/track_descriptor.pzc.h"
#include "perfetto/public/protos/trace/track_event/track_event.pzc.h"
#include "perfetto/public/protos/trace/trigger.pzc.h"
#include "perfetto/public/te_category_macros.h"
#include "perfetto/public/te_macros.h"
#include "perfetto/public/tracing_session.h"
#include "perfetto/public/track_event.h"
#include "perfetto/tracing/core/flush_flags.h"
#include "perfetto/tracing/data_source.h"

#include "test/gtest_and_gmock.h"

#include "src/shared_lib/reset_for_testing.h"
#include "src/shared_lib/test/protos/extensions.pzc.h"
#include "src/shared_lib/test/protos/test_messages.pzc.h"
#include "src/shared_lib/test/utils.h"
#include "src/tracing/test/api_test_support.h"

// Tests for the perfetto shared library.

namespace {

using ::perfetto::shlib::test_utils::AllFieldsWithId;
using ::perfetto::shlib::test_utils::DoubleField;
using ::perfetto::shlib::test_utils::FieldView;
using ::perfetto::shlib::test_utils::Fixed32Field;
using ::perfetto::shlib::test_utils::Fixed64Field;
using ::perfetto::shlib::test_utils::FloatField;
using ::perfetto::shlib::test_utils::IdFieldView;
using ::perfetto::shlib::test_utils::MsgField;
using ::perfetto::shlib::test_utils::PbField;
using ::perfetto::shlib::test_utils::StringField;
using ::perfetto::shlib::test_utils::TracingSession;
using ::perfetto::shlib::test_utils::VarIntField;
using ::perfetto::shlib::test_utils::WaitableEvent;
using ::testing::_;
using ::testing::AllOf;
using ::testing::DoAll;
using ::testing::ElementsAre;
using ::testing::InSequence;
using ::testing::IsNull;
using ::testing::MockFunction;
using ::testing::NiceMock;
using ::testing::ResultOf;
using ::testing::Return;
using ::testing::SaveArg;
using ::testing::StrictMock;
using ::testing::UnorderedElementsAre;

constexpr char kDataSourceName1[] = "dev.perfetto.example_data_source";
struct PerfettoDs data_source_1 = PERFETTO_DS_INIT();

constexpr char kDataSourceName2[] = "dev.perfetto.example_data_source2";
struct PerfettoDs data_source_2 = PERFETTO_DS_INIT();
void* const kDataSource2UserArg = reinterpret_cast<void*>(0x555);

constexpr char kDataSourceNameProtoVm[] =
    "dev.perfetto.example_data_source_protovm";
struct PerfettoDs data_source_protovm = PERFETTO_DS_INIT();
constexpr uint8_t kProtoVmProgram[] = {0x08, 0x01};  // proto = { version: 1}

#define TEST_CATEGORIES(C) \
  C(cat1, "cat1", "") C(cat2, "cat2", "") C(cat3, "cat3", "")
PERFETTO_TE_CATEGORIES_DEFINE(TEST_CATEGORIES)

class MockDs2Callbacks : testing::Mock {
 public:
  MOCK_METHOD(void*,
              OnSetup,
              (struct PerfettoDsImpl*,
               PerfettoDsInstanceIndex inst_id,
               void* ds_config,
               size_t ds_config_size,
               void* user_arg,
               struct PerfettoDsOnSetupArgs* args));
  MOCK_METHOD(void,
              OnStart,
              (struct PerfettoDsImpl*,
               PerfettoDsInstanceIndex inst_id,
               void* user_arg,
               void* inst_ctx,
               struct PerfettoDsOnStartArgs* args));
  MOCK_METHOD(void,
              OnStop,
              (struct PerfettoDsImpl*,
               PerfettoDsInstanceIndex inst_id,
               void* user_arg,
               void* inst_ctx,
               struct PerfettoDsOnStopArgs* args));
  MOCK_METHOD(void,
              OnDestroy,
              (struct PerfettoDsImpl*, void* user_arg, void* inst_ctx));
  MOCK_METHOD(void,
              OnFlush,
              (struct PerfettoDsImpl*,
               PerfettoDsInstanceIndex inst_id,
               void* user_arg,
               void* inst_ctx,
               struct PerfettoDsOnFlushArgs* args));
  MOCK_METHOD(void,
              WillClearIncrementalState,
              (struct PerfettoDsImpl*,
               PerfettoDsInstanceIndex inst_id,
               void* user_arg,
               void* inst_ctx,
               struct PerfettoDsWillClearIncrementalStateArgs* args));
  MOCK_METHOD(void*,
              OnCreateTls,
              (struct PerfettoDsImpl*,
               PerfettoDsInstanceIndex inst_id,
               struct PerfettoDsTracerImpl* tracer,
               void* user_arg));
  MOCK_METHOD(void, OnDeleteTls, (void*));
  MOCK_METHOD(void*,
              OnCreateIncr,
              (struct PerfettoDsImpl*,
               PerfettoDsInstanceIndex inst_id,
               struct PerfettoDsTracerImpl* tracer,
               void* user_arg));
  MOCK_METHOD(void, OnDeleteIncr, (void*));
  MOCK_METHOD(bool, OnClearIncr, (void*, void*));
};

TEST(SharedLibProtobufTest, PerfettoPbDecoderIteratorExample) {
  // # proto-message: perfetto.protos.TestEvent
  // counter: 5
  // payload {
  //   str: "hello"
  //   single_int: -1
  // }
  std::string_view msg =
      "\x18\x05\x2a\x12\x0a\x05\x68\x65\x6c\x6c\x6f\x28\xff\xff\xff\xff\xff\xff"
      "\xff\xff\xff\x01";
  size_t n_counter = 0;
  size_t n_payload = 0;
  size_t n_payload_str = 0;
  size_t n_payload_single_int = 0;
  for (struct PerfettoPbDecoderIterator it =
           PerfettoPbDecoderIterateBegin(msg.data(), msg.size());
       it.field.status != PERFETTO_PB_DECODER_DONE;
       PerfettoPbDecoderIterateNext(&it)) {
    if (it.field.status != PERFETTO_PB_DECODER_OK) {
      ADD_FAILURE() << "Failed to parse main message";
      break;
    }
    switch (it.field.id) {
      case perfetto_protos_TestEvent_counter_field_number:
        n_counter++;
        EXPECT_EQ(it.field.wire_type, PERFETTO_PB_WIRE_TYPE_VARINT);
        {
          uint64_t val = 0;
          EXPECT_TRUE(PerfettoPbDecoderFieldGetUint64(&it.field, &val));
          EXPECT_EQ(val, 5u);
        }
        break;
      case perfetto_protos_TestEvent_payload_field_number:
        n_payload++;
        EXPECT_EQ(it.field.wire_type, PERFETTO_PB_WIRE_TYPE_DELIMITED);
        for (struct PerfettoPbDecoderIterator it2 =
                 PerfettoPbDecoderIterateNestedBegin(it.field.value.delimited);
             it2.field.status != PERFETTO_PB_DECODER_DONE;
             PerfettoPbDecoderIterateNext(&it2)) {
          if (it2.field.status != PERFETTO_PB_DECODER_OK) {
            ADD_FAILURE() << "Failed to parse nested message";
            break;
          }
          switch (it2.field.id) {
            case perfetto_protos_TestEvent_TestPayload_str_field_number:
              n_payload_str++;
              EXPECT_EQ(it2.field.wire_type, PERFETTO_PB_WIRE_TYPE_DELIMITED);
              EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(
                                             it2.field.value.delimited.start),
                                         it2.field.value.delimited.len),
                        "hello");
              break;
            case perfetto_protos_TestEvent_TestPayload_single_int_field_number:
              EXPECT_EQ(it2.field.wire_type, PERFETTO_PB_WIRE_TYPE_VARINT);
              n_payload_single_int++;
              {
                int32_t val = 0;
                EXPECT_TRUE(PerfettoPbDecoderFieldGetInt32(&it2.field, &val));
                EXPECT_EQ(val, -1);
              }
              break;
            default:
              ADD_FAILURE() << "Unexpected nested field.id";
              break;
          }
        }
        break;
      default:
        ADD_FAILURE() << "Unexpected field.id";
        break;
    }
  }
  EXPECT_EQ(n_counter, 1u);
  EXPECT_EQ(n_payload, 1u);
  EXPECT_EQ(n_payload_str, 1u);
  EXPECT_EQ(n_payload_single_int, 1u);
}

class SharedLibProtozeroSerializationTest : public testing::Test {
 protected:
  SharedLibProtozeroSerializationTest() {
    hb = PerfettoHeapBufferCreate(&writer);
  }

  std::vector<uint8_t> GetData() {
    std::vector<uint8_t> data;
    size_t size = PerfettoPbMsgWriterGetWrittenSize(&writer);
    data.resize(size);
    PerfettoHeapBufferCopyInto(hb, &writer, data.data(), data.size());
    return data;
  }

  ~SharedLibProtozeroSerializationTest() {
    PerfettoHeapBufferDestroy(hb, &writer);
  }

  template <typename T>
  static std::vector<T> ParsePackedVarInt(const std::string& data) {
    std::vector<T> ret;
    const uint8_t* read_ptr = reinterpret_cast<const uint8_t*>(data.data());
    const uint8_t* const end = read_ptr + data.size();
    while (read_ptr != end) {
      uint64_t val;
      const uint8_t* new_read_ptr = PerfettoPbParseVarInt(read_ptr, end, &val);
      if (new_read_ptr == read_ptr) {
        ADD_FAILURE();
        return ret;
      }
      read_ptr = new_read_ptr;
      ret.push_back(static_cast<T>(val));
    }
    return ret;
  }

  template <typename T>
  static std::vector<T> ParsePackedFixed(const std::string& data) {
    std::vector<T> ret;
    if (data.size() % sizeof(T)) {
      ADD_FAILURE();
      return ret;
    }
    const uint8_t* read_ptr = reinterpret_cast<const uint8_t*>(data.data());
    const uint8_t* end = read_ptr + data.size();
    while (read_ptr < end) {
      ret.push_back(perfetto::base::LoadLE<T>(read_ptr));
      read_ptr += sizeof(T);
    }
    return ret;
  }

  struct PerfettoPbMsgWriter writer;
  struct PerfettoHeapBuffer* hb;
};

TEST_F(SharedLibProtozeroSerializationTest, FinalizeRootAndReuse) {
  PerfettoPbMsg msg;
  PerfettoPbMsgInit(&msg, &writer);
  EXPECT_FALSE(msg.is_finalized);
  EXPECT_EQ(PerfettoPbMsgFinalize(&msg), 0u);
  EXPECT_TRUE(msg.is_finalized);
  EXPECT_EQ(PerfettoPbMsgFinalize(&msg), 0u);
  EXPECT_TRUE(GetData().empty());

  PerfettoPbMsgInit(&msg, &writer);
  EXPECT_FALSE(msg.is_finalized);
  PerfettoPbMsgAppendType0Field(&msg, 1, 42);
  EXPECT_EQ(PerfettoPbMsgFinalize(&msg), 2u);
  EXPECT_TRUE(msg.is_finalized);
  const auto data = GetData();
  EXPECT_EQ(PerfettoPbMsgFinalize(&msg), data.size());
  EXPECT_EQ(GetData(), data);
  EXPECT_THAT(FieldView(data), ElementsAre(PbField(1, VarIntField(42))));
}

TEST_F(SharedLibProtozeroSerializationTest, FinalizeChildBeforeEndNested) {
  PerfettoPbMsg parent;
  PerfettoPbMsg child;
  PerfettoPbMsgInit(&parent, &writer);
  PerfettoPbMsgBeginNested(&parent, &child, 1);
  EXPECT_FALSE(child.is_finalized);
  PerfettoPbMsgAppendType0Field(&child, 2, 42);
  EXPECT_EQ(PerfettoPbMsgFinalize(&child), 2u);
  EXPECT_TRUE(child.is_finalized);
  EXPECT_FALSE(parent.is_finalized);
  EXPECT_EQ(parent.nested, &child);
  EXPECT_EQ(parent.size, 5u);
  const auto data = GetData();
  EXPECT_EQ(PerfettoPbMsgFinalize(&child), 2u);
  EXPECT_EQ(GetData(), data);

  PerfettoPbMsgEndNested(&parent);
  EXPECT_EQ(parent.nested, nullptr);
  EXPECT_EQ(parent.size, data.size());
  EXPECT_EQ(PerfettoPbMsgFinalize(&child), 2u);
  EXPECT_EQ(parent.size, data.size());

  PerfettoPbMsgBeginNested(&parent, &child, 3);
  EXPECT_FALSE(child.is_finalized);
  EXPECT_EQ(child.size, 0u);
  EXPECT_EQ(PerfettoPbMsgFinalize(&child), 0u);
  EXPECT_TRUE(child.is_finalized);
  EXPECT_EQ(PerfettoPbMsgFinalize(&parent), data.size() + 5);
  EXPECT_EQ(parent.nested, nullptr);
  const auto final_data = GetData();
  EXPECT_EQ(PerfettoPbMsgFinalize(&parent), final_data.size());
  EXPECT_EQ(GetData(), final_data);
  EXPECT_THAT(
      FieldView(final_data),
      ElementsAre(
          PbField(1, MsgField(ElementsAre(PbField(2, VarIntField(42))))),
          PbField(3, MsgField(ElementsAre()))));
}

TEST_F(SharedLibProtozeroSerializationTest,
       FinalizeOpenDescendantsAcrossChunks) {
  PerfettoPbMsg root;
  PerfettoPbMsg child;
  PerfettoPbMsg grandchild;
  PerfettoPbMsgInit(&root, &writer);
  PerfettoPbMsgBeginNested(&root, &child, 1);
  PerfettoPbMsgBeginNested(&child, &grandchild, 2);
  const std::string payload(PerfettoPbMsgWriterAvailableBytes(&writer) + 1,
                            'x');
  PerfettoPbMsgAppendCStrField(&grandchild, 3, payload.c_str());
  EXPECT_GT(writer.written_previously, 0u);

  EXPECT_EQ(PerfettoPbMsgFinalize(&root), GetData().size());
  EXPECT_TRUE(root.is_finalized);
  EXPECT_TRUE(child.is_finalized);
  EXPECT_TRUE(grandchild.is_finalized);
  EXPECT_EQ(root.nested, nullptr);
  EXPECT_EQ(child.nested, nullptr);
  const auto data = GetData();
  EXPECT_EQ(PerfettoPbMsgFinalize(&grandchild), grandchild.size);
  EXPECT_EQ(PerfettoPbMsgFinalize(&child), child.size);
  EXPECT_EQ(PerfettoPbMsgFinalize(&root), data.size());
  EXPECT_EQ(GetData(), data);
  EXPECT_THAT(
      FieldView(data),
      ElementsAre(PbField(
          1,
          MsgField(ElementsAre(PbField(
              2, MsgField(ElementsAre(PbField(3, StringField(payload))))))))));
}

#ifndef NDEBUG
TEST_F(SharedLibProtozeroSerializationTest, WritesAfterFinalizeAssert) {
  PerfettoPbMsg root;
  PerfettoPbMsg child;
  PerfettoPbMsgInit(&root, &writer);
  PerfettoPbMsgBeginNested(&root, &child, 1);
  PerfettoPbMsgFinalize(&root);

  EXPECT_DEATH_IF_SUPPORTED(PerfettoPbMsgAppendByte(&root, 0), "is_finalized");
  EXPECT_DEATH_IF_SUPPORTED(PerfettoPbMsgAppendByte(&child, 0), "is_finalized");
  EXPECT_DEATH_IF_SUPPORTED(PerfettoPbMsgBeginNested(&root, &child, 2),
                            "is_finalized");
}
#endif

TEST_F(SharedLibProtozeroSerializationTest, SimpleFieldsNoNesting) {
  struct protozero_test_protos_EveryField msg;
  PerfettoPbMsgInit(&msg.msg, &writer);

  protozero_test_protos_EveryField_set_field_int32(&msg, -1);
  protozero_test_protos_EveryField_set_field_int64(&msg, -333123456789ll);
  protozero_test_protos_EveryField_set_field_uint32(&msg, 600);
  protozero_test_protos_EveryField_set_field_uint64(&msg, 333123456789ll);
  protozero_test_protos_EveryField_set_field_sint32(&msg, -5);
  protozero_test_protos_EveryField_set_field_sint64(&msg, -9000);
  protozero_test_protos_EveryField_set_field_fixed32(&msg, 12345);
  protozero_test_protos_EveryField_set_field_fixed64(&msg, 444123450000ll);
  protozero_test_protos_EveryField_set_field_sfixed32(&msg, -69999);
  protozero_test_protos_EveryField_set_field_sfixed64(&msg, -200);
  protozero_test_protos_EveryField_set_field_float(&msg, 3.14f);
  protozero_test_protos_EveryField_set_field_double(&msg, 0.5555);
  protozero_test_protos_EveryField_set_field_bool(&msg, true);
  protozero_test_protos_EveryField_set_small_enum(&msg,
                                                  protozero_test_protos_TO_BE);
  protozero_test_protos_EveryField_set_signed_enum(
      &msg, protozero_test_protos_NEGATIVE);
  protozero_test_protos_EveryField_set_big_enum(&msg,
                                                protozero_test_protos_BEGIN);
  protozero_test_protos_EveryField_set_cstr_field_string(&msg, "FizzBuzz");
  protozero_test_protos_EveryField_set_field_bytes(&msg, "\x11\x00\xBE\xEF", 4);
  protozero_test_protos_EveryField_set_repeated_int32(&msg, 1);
  protozero_test_protos_EveryField_set_repeated_int32(&msg, -1);
  protozero_test_protos_EveryField_set_repeated_int32(&msg, 100);
  protozero_test_protos_EveryField_set_repeated_int32(&msg, 2000000);

  EXPECT_THAT(
      FieldView(GetData()),
      ElementsAre(
          PbField(protozero_test_protos_EveryField_field_int32_field_number,
                  VarIntField(static_cast<uint64_t>(-1))),
          PbField(protozero_test_protos_EveryField_field_int64_field_number,
                  VarIntField(static_cast<uint64_t>(INT64_C(-333123456789)))),
          PbField(protozero_test_protos_EveryField_field_uint32_field_number,
                  VarIntField(600)),
          PbField(protozero_test_protos_EveryField_field_uint64_field_number,
                  VarIntField(UINT64_C(333123456789))),
          PbField(protozero_test_protos_EveryField_field_sint32_field_number,
                  VarIntField(ResultOf(
                      [](uint64_t val) {
                        return PerfettoPbZigZagDecode32(
                            static_cast<uint32_t>(val));
                      },
                      -5))),
          PbField(protozero_test_protos_EveryField_field_sint64_field_number,
                  VarIntField(ResultOf(PerfettoPbZigZagDecode64, -9000))),
          PbField(protozero_test_protos_EveryField_field_fixed32_field_number,
                  Fixed32Field(12345)),
          PbField(protozero_test_protos_EveryField_field_fixed64_field_number,
                  Fixed64Field(UINT64_C(444123450000))),
          PbField(protozero_test_protos_EveryField_field_sfixed32_field_number,
                  Fixed32Field(static_cast<uint32_t>(-69999))),
          PbField(protozero_test_protos_EveryField_field_sfixed64_field_number,
                  Fixed64Field(static_cast<uint64_t>(-200))),
          PbField(protozero_test_protos_EveryField_field_float_field_number,
                  FloatField(3.14f)),
          PbField(protozero_test_protos_EveryField_field_double_field_number,
                  DoubleField(0.5555)),
          PbField(protozero_test_protos_EveryField_field_bool_field_number,
                  VarIntField(true)),
          PbField(protozero_test_protos_EveryField_small_enum_field_number,
                  VarIntField(protozero_test_protos_TO_BE)),
          PbField(protozero_test_protos_EveryField_signed_enum_field_number,
                  VarIntField(protozero_test_protos_NEGATIVE)),
          PbField(protozero_test_protos_EveryField_big_enum_field_number,
                  VarIntField(protozero_test_protos_BEGIN)),
          PbField(protozero_test_protos_EveryField_field_string_field_number,
                  StringField("FizzBuzz")),
          PbField(protozero_test_protos_EveryField_field_bytes_field_number,
                  StringField(std::string_view("\x11\x00\xBE\xEF", 4))),
          PbField(protozero_test_protos_EveryField_repeated_int32_field_number,
                  VarIntField(1)),
          PbField(protozero_test_protos_EveryField_repeated_int32_field_number,
                  VarIntField(static_cast<uint64_t>(-1))),
          PbField(protozero_test_protos_EveryField_repeated_int32_field_number,
                  VarIntField(100)),
          PbField(protozero_test_protos_EveryField_repeated_int32_field_number,
                  VarIntField(2000000))));
}

TEST_F(SharedLibProtozeroSerializationTest, NestedMessages) {
  struct protozero_test_protos_NestedA msg_a;
  PerfettoPbMsgInit(&msg_a.msg, &writer);

  {
    struct protozero_test_protos_NestedA_NestedB msg_b;
    protozero_test_protos_NestedA_begin_repeated_a(&msg_a, &msg_b);
    {
      struct protozero_test_protos_NestedA_NestedB_NestedC msg_c;
      protozero_test_protos_NestedA_NestedB_begin_value_b(&msg_b, &msg_c);
      protozero_test_protos_NestedA_NestedB_NestedC_set_value_c(&msg_c, 321);
      protozero_test_protos_NestedA_NestedB_end_value_b(&msg_b, &msg_c);
    }
    protozero_test_protos_NestedA_end_repeated_a(&msg_a, &msg_b);
  }
  {
    struct protozero_test_protos_NestedA_NestedB msg_b;
    protozero_test_protos_NestedA_begin_repeated_a(&msg_a, &msg_b);
    protozero_test_protos_NestedA_end_repeated_a(&msg_a, &msg_b);
  }
  {
    struct protozero_test_protos_NestedA_NestedB_NestedC msg_c;
    protozero_test_protos_NestedA_begin_super_nested(&msg_a, &msg_c);
    protozero_test_protos_NestedA_NestedB_NestedC_set_value_c(&msg_c, 1000);
    protozero_test_protos_NestedA_end_super_nested(&msg_a, &msg_c);
  }

  EXPECT_THAT(
      FieldView(GetData()),
      ElementsAre(
          PbField(
              protozero_test_protos_NestedA_repeated_a_field_number,
              MsgField(ElementsAre(PbField(
                  protozero_test_protos_NestedA_NestedB_value_b_field_number,
                  MsgField(ElementsAre(PbField(
                      protozero_test_protos_NestedA_NestedB_NestedC_value_c_field_number,
                      VarIntField(321)))))))),
          PbField(protozero_test_protos_NestedA_repeated_a_field_number,
                  MsgField(ElementsAre())),
          PbField(
              protozero_test_protos_NestedA_super_nested_field_number,
              MsgField(ElementsAre(PbField(
                  protozero_test_protos_NestedA_NestedB_NestedC_value_c_field_number,
                  VarIntField(1000)))))));
}

TEST_F(SharedLibProtozeroSerializationTest, Extensions) {
  struct protozero_test_protos_RealFakeEvent base;
  PerfettoPbMsgInit(&base.msg, &writer);

  {
    struct protozero_test_protos_SystemA msg_a;
    protozero_test_protos_BrowserExtension_begin_extension_a(&base, &msg_a);
    protozero_test_protos_SystemA_set_cstr_string_a(&msg_a, "str_a");
    protozero_test_protos_BrowserExtension_end_extension_a(&base, &msg_a);
  }
  {
    struct protozero_test_protos_SystemB msg_b;
    protozero_test_protos_BrowserExtension_begin_extension_b(&base, &msg_b);
    protozero_test_protos_SystemB_set_cstr_string_b(&msg_b, "str_b");
    protozero_test_protos_BrowserExtension_end_extension_b(&base, &msg_b);
  }

  protozero_test_protos_RealFakeEvent_set_cstr_base_string(&base, "str");

  EXPECT_THAT(
      FieldView(GetData()),
      ElementsAre(
          PbField(
              protozero_test_protos_BrowserExtension_extension_a_field_number,
              MsgField(ElementsAre(
                  PbField(protozero_test_protos_SystemA_string_a_field_number,
                          StringField("str_a"))))),
          PbField(
              protozero_test_protos_BrowserExtension_extension_b_field_number,
              MsgField(ElementsAre(
                  PbField(protozero_test_protos_SystemB_string_b_field_number,
                          StringField("str_b"))))),
          PbField(protozero_test_protos_RealFakeEvent_base_string_field_number,
                  StringField("str"))));
}

TEST_F(SharedLibProtozeroSerializationTest, PackedRepeatedMsgVarInt) {
  struct protozero_test_protos_PackedRepeatedFields msg;
  PerfettoPbMsgInit(&msg.msg, &writer);

  {
    PerfettoPbPackedMsgInt32 f;
    protozero_test_protos_PackedRepeatedFields_begin_field_int32(&msg, &f);
    PerfettoPbPackedMsgInt32Append(&f, 42);
    PerfettoPbPackedMsgInt32Append(&f, 255);
    PerfettoPbPackedMsgInt32Append(&f, -1);
    protozero_test_protos_PackedRepeatedFields_end_field_int32(&msg, &f);
  }

  {
    PerfettoPbPackedMsgInt64 f;
    protozero_test_protos_PackedRepeatedFields_begin_field_int64(&msg, &f);
    PerfettoPbPackedMsgInt64Append(&f, INT64_C(3000000000));
    PerfettoPbPackedMsgInt64Append(&f, INT64_C(-3000000000));
    protozero_test_protos_PackedRepeatedFields_end_field_int64(&msg, &f);
  }

  {
    PerfettoPbPackedMsgUint32 f;
    protozero_test_protos_PackedRepeatedFields_begin_field_uint32(&msg, &f);
    PerfettoPbPackedMsgUint32Append(&f, 42);
    PerfettoPbPackedMsgUint32Append(&f, UINT32_C(3000000000));
    protozero_test_protos_PackedRepeatedFields_end_field_uint32(&msg, &f);
  }

  {
    PerfettoPbPackedMsgUint64 f;
    protozero_test_protos_PackedRepeatedFields_begin_field_uint64(&msg, &f);
    PerfettoPbPackedMsgUint64Append(&f, 42);
    PerfettoPbPackedMsgUint64Append(&f, UINT64_C(5000000000));
    protozero_test_protos_PackedRepeatedFields_end_field_uint64(&msg, &f);
  }

  {
    PerfettoPbPackedMsgInt32 f;
    protozero_test_protos_PackedRepeatedFields_begin_signed_enum(&msg, &f);
    PerfettoPbPackedMsgInt32Append(&f, protozero_test_protos_POSITIVE);
    PerfettoPbPackedMsgInt32Append(&f, protozero_test_protos_NEGATIVE);
    protozero_test_protos_PackedRepeatedFields_end_signed_enum(&msg, &f);
  }

  EXPECT_THAT(
      FieldView(GetData()),
      ElementsAre(
          PbField(
              protozero_test_protos_PackedRepeatedFields_field_int32_field_number,
              StringField(ResultOf(ParsePackedVarInt<int32_t>,
                                   ElementsAre(42, 255, -1)))),
          PbField(
              protozero_test_protos_PackedRepeatedFields_field_int64_field_number,
              StringField(ResultOf(
                  ParsePackedVarInt<int64_t>,
                  ElementsAre(INT64_C(3000000000), INT64_C(-3000000000))))),
          PbField(
              protozero_test_protos_PackedRepeatedFields_field_uint32_field_number,
              StringField(ResultOf(ParsePackedVarInt<uint32_t>,
                                   ElementsAre(42, UINT32_C(3000000000))))),
          PbField(
              protozero_test_protos_PackedRepeatedFields_field_uint64_field_number,
              StringField(ResultOf(ParsePackedVarInt<uint64_t>,
                                   ElementsAre(42, UINT64_C(5000000000))))),
          PbField(
              protozero_test_protos_PackedRepeatedFields_signed_enum_field_number,
              StringField(
                  ResultOf(ParsePackedVarInt<int32_t>,
                           ElementsAre(protozero_test_protos_POSITIVE,
                                       protozero_test_protos_NEGATIVE))))));
}

TEST_F(SharedLibProtozeroSerializationTest, PackedRepeatedMsgFixed) {
  struct protozero_test_protos_PackedRepeatedFields msg;
  PerfettoPbMsgInit(&msg.msg, &writer);

  {
    PerfettoPbPackedMsgFixed32 f;
    protozero_test_protos_PackedRepeatedFields_begin_field_fixed32(&msg, &f);
    PerfettoPbPackedMsgFixed32Append(&f, 42);
    PerfettoPbPackedMsgFixed32Append(&f, UINT32_C(3000000000));
    protozero_test_protos_PackedRepeatedFields_end_field_fixed32(&msg, &f);
  }

  {
    PerfettoPbPackedMsgFixed64 f;
    protozero_test_protos_PackedRepeatedFields_begin_field_fixed64(&msg, &f);
    PerfettoPbPackedMsgFixed64Append(&f, 42);
    PerfettoPbPackedMsgFixed64Append(&f, UINT64_C(5000000000));
    protozero_test_protos_PackedRepeatedFields_end_field_fixed64(&msg, &f);
  }

  {
    PerfettoPbPackedMsgSfixed32 f;
    protozero_test_protos_PackedRepeatedFields_begin_field_sfixed32(&msg, &f);
    PerfettoPbPackedMsgSfixed32Append(&f, 42);
    PerfettoPbPackedMsgSfixed32Append(&f, 255);
    PerfettoPbPackedMsgSfixed32Append(&f, -1);
    protozero_test_protos_PackedRepeatedFields_end_field_sfixed32(&msg, &f);
  }

  {
    PerfettoPbPackedMsgSfixed64 f;
    protozero_test_protos_PackedRepeatedFields_begin_field_sfixed64(&msg, &f);
    PerfettoPbPackedMsgSfixed64Append(&f, INT64_C(3000000000));
    PerfettoPbPackedMsgSfixed64Append(&f, INT64_C(-3000000000));
    protozero_test_protos_PackedRepeatedFields_end_field_sfixed64(&msg, &f);
  }

  {
    PerfettoPbPackedMsgFloat f;
    protozero_test_protos_PackedRepeatedFields_begin_field_float(&msg, &f);
    PerfettoPbPackedMsgFloatAppend(&f, 3.14f);
    PerfettoPbPackedMsgFloatAppend(&f, 42.1f);
    protozero_test_protos_PackedRepeatedFields_end_field_float(&msg, &f);
  }

  {
    PerfettoPbPackedMsgDouble f;
    protozero_test_protos_PackedRepeatedFields_begin_field_double(&msg, &f);
    PerfettoPbPackedMsgDoubleAppend(&f, 3.14);
    PerfettoPbPackedMsgDoubleAppend(&f, 42.1);
    protozero_test_protos_PackedRepeatedFields_end_field_double(&msg, &f);
  }

  EXPECT_THAT(
      FieldView(GetData()),
      ElementsAre(
          PbField(
              protozero_test_protos_PackedRepeatedFields_field_fixed32_field_number,
              StringField(ResultOf(ParsePackedFixed<uint32_t>,
                                   ElementsAre(42, UINT32_C(3000000000))))),
          PbField(
              protozero_test_protos_PackedRepeatedFields_field_fixed64_field_number,
              StringField(ResultOf(ParsePackedFixed<uint64_t>,
                                   ElementsAre(42, UINT64_C(5000000000))))),
          PbField(
              protozero_test_protos_PackedRepeatedFields_field_sfixed32_field_number,
              StringField(ResultOf(ParsePackedFixed<int32_t>,
                                   ElementsAre(42, 255, -1)))),
          PbField(
              protozero_test_protos_PackedRepeatedFields_field_sfixed64_field_number,
              StringField(ResultOf(
                  ParsePackedFixed<int64_t>,
                  ElementsAre(INT64_C(3000000000), INT64_C(-3000000000))))),
          PbField(
              protozero_test_protos_PackedRepeatedFields_field_float_field_number,
              StringField(ResultOf(ParsePackedFixed<float>,
                                   ElementsAre(3.14f, 42.1f)))),
          PbField(
              protozero_test_protos_PackedRepeatedFields_field_double_field_number,
              StringField(ResultOf(ParsePackedFixed<double>,
                                   ElementsAre(3.14, 42.1))))));
}

// --- C proto-group encoding tests ---

TEST_F(SharedLibProtozeroSerializationTest, ProtoGroupGeneratedMessages) {
  protozero_test_protos_EveryField root, outer, inner, leaf;
  writer.encoding = PERFETTO_PB_MSG_ENCODING_PROTO_GROUP;
  PerfettoPbMsgInit(&root.msg, &writer);
  protozero_test_protos_EveryField_begin_field_nested(&root, &outer);
  protozero_test_protos_EveryField_begin_field_nested(&outer, &inner);
  protozero_test_protos_EveryField_begin_field_nested(&inner, &leaf);
  protozero_test_protos_EveryField_set_field_int32(&leaf, 150);
  protozero_test_protos_EveryField_end_field_nested(&root, &outer);
  protozero_test_protos_EveryField_set_field_int32(&root, 42);
  EXPECT_EQ(11u, PerfettoPbMsgFinalize(&root.msg));
  EXPECT_EQ(11u, PerfettoPbMsgFinalize(&root.msg));
  EXPECT_EQ(GetData(), (std::vector<uint8_t>{0x73, 0x73, 0x73, 0x08, 0x96, 0x01,
                                             0x04, 0x04, 0x04, 0x08, 0x2a}));
}

TEST_F(SharedLibProtozeroSerializationTest, ProtoGroupEmptyAndReset) {
  PerfettoPbMsg root, child;
  writer.encoding = PERFETTO_PB_MSG_ENCODING_PROTO_GROUP;
  PerfettoPbMsgInit(&root, &writer);
  EXPECT_EQ(0u, PerfettoPbMsgFinalize(&root));
  EXPECT_EQ(0u, PerfettoPbMsgFinalize(&root));
  EXPECT_TRUE(GetData().empty());
  writer.encoding = PERFETTO_PB_MSG_ENCODING_PROTO_GROUP;
  PerfettoPbMsgInit(&root, &writer);
  PerfettoPbMsgBeginNested(&root, &child, 1);
  EXPECT_EQ(2u, PerfettoPbMsgFinalize(&root));
  writer.encoding = PERFETTO_PB_MSG_ENCODING_LENGTH_DELIMITED;
  PerfettoPbMsgInit(&root, &writer);
  PerfettoPbMsgBeginNested(&root, &child, 1);
  EXPECT_EQ(5u, PerfettoPbMsgFinalize(&root));
  EXPECT_EQ(GetData(),
            (std::vector<uint8_t>{0x0b, 0x04, 0x0a, 0x80, 0x80, 0x80, 0}));
}

TEST_F(SharedLibProtozeroSerializationTest, ProtoGroupHighFieldIdAndSiblings) {
  PerfettoPbMsg root, child;
  writer.encoding = PERFETTO_PB_MSG_ENCODING_PROTO_GROUP;
  PerfettoPbMsgInit(&root, &writer);
  PerfettoPbMsgBeginNested(&root, &child, 100);
  PerfettoPbMsgAppendType0Field(&child, 1, 0);

  // The child's size excludes its closing byte. PerfettoPbMsgEndNested()
  // writes that byte, once.
  EXPECT_EQ(2u, PerfettoPbMsgFinalize(&child));
  EXPECT_EQ(2u, PerfettoPbMsgFinalize(&child));
  PerfettoPbMsgEndNested(&root);

  PerfettoPbMsgBeginNested(&root, &child, 1);
  PerfettoPbMsgAppendType0Field(&child, 2, 150);
  PerfettoPbMsgEndNested(&root);
  PerfettoPbMsgAppendType0Field(&root, 2, 42);
  EXPECT_EQ(12u, PerfettoPbMsgFinalize(&root));
  EXPECT_EQ(GetData(),
            (std::vector<uint8_t>{0xa3, 0x06, 0x08, 0, 0x04, 0x0b, 0x10, 0x96,
                                  0x01, 0x04, 0x10, 0x2a}));
}

TEST_F(SharedLibProtozeroSerializationTest, ProtoGroupCloseAtChunkBoundary) {
  PerfettoPbMsg root, child;
  writer.encoding = PERFETTO_PB_MSG_ENCODING_PROTO_GROUP;
  PerfettoPbMsgInit(&root, &writer);
  PerfettoPbMsgBeginNested(&root, &child, 1);
  // The heap buffer hands out 4096-byte slices. The start tag, the field tag,
  // the 2-byte length and the payload fill the first slice exactly.
  constexpr size_t kSliceSize = 4096;
  constexpr size_t kPreambleSize = 4;
  const std::vector<uint8_t> payload(kSliceSize - kPreambleSize, 0x55);
  PerfettoPbMsgAppendType2Field(&child, 2, payload.data(), payload.size());
  ASSERT_EQ(0u, PerfettoPbMsgWriterAvailableBytes(&writer));
  EXPECT_EQ(nullptr, child.size_field);
  const auto published = GetData();
  ASSERT_EQ(kSliceSize, published.size());
  EXPECT_EQ(kSliceSize + 1, PerfettoPbMsgFinalize(&root));
  EXPECT_EQ(kSliceSize + 1, PerfettoPbMsgFinalize(&root));
  auto expected = std::vector<uint8_t>{0x0b, 0x12, 0xfc, 0x1f};
  expected.insert(expected.end(), payload.begin(), payload.end());
  EXPECT_EQ(expected, published);
  expected.push_back(0x04);
  EXPECT_EQ(expected, GetData());
}

TEST_F(SharedLibProtozeroSerializationTest, ProtoGroupStringAndBytes) {
  protozero_test_protos_EveryField root;
  writer.encoding = PERFETTO_PB_MSG_ENCODING_PROTO_GROUP;
  PerfettoPbMsgInit(&root.msg, &writer);
  protozero_test_protos_EveryField_set_cstr_field_string(&root, "a");
  protozero_test_protos_EveryField_set_field_string(&root, "bc", 2);
  protozero_test_protos_EveryField_set_field_bytes(&root, "\x11\x00\xbe\xef",
                                                   4);
  EXPECT_EQ(16u, PerfettoPbMsgFinalize(&root.msg));
  EXPECT_EQ(GetData(),
            (std::vector<uint8_t>{0xa2, 0x1f, 1, 'a', 0xa2, 0x1f, 2, 'b', 'c',
                                  0xca, 0x1f, 4, 0x11, 0, 0xbe, 0xef}));
}

TEST_F(SharedLibProtozeroSerializationTest, ProtoGroupIncrementalPackedAborts) {
  protozero_test_protos_PackedRepeatedFields root;
  writer.encoding = PERFETTO_PB_MSG_ENCODING_PROTO_GROUP;
  PerfettoPbMsgInit(&root.msg, &writer);
  PerfettoPbPackedMsgInt32 payload;
  // abort() prints no message, so the matcher is empty.
  EXPECT_DEATH_IF_SUPPORTED(
      protozero_test_protos_PackedRepeatedFields_begin_field_int32(&root,
                                                                   &payload),
      "");
}

class SharedLibDataSourceTest : public testing::Test {
 protected:
  void SetUp() override {
    struct PerfettoProducerInitArgs args = PERFETTO_PRODUCER_INIT_ARGS_INIT();
    args.backends = PERFETTO_BACKEND_IN_PROCESS;
    PerfettoProducerInit(args);
    PerfettoDsRegister(&data_source_1, kDataSourceName1,
                       PerfettoDsParamsDefault());
    RegisterDataSource2();
    RegisterDataSourceProtoVm();
    // Claim the thread-local state at the indexes of these data sources, in
    // case an earlier test on this thread left it.
    for (struct PerfettoDsImpl* impl :
         {data_source_1.impl, data_source_2.impl, data_source_protovm.impl}) {
      perfetto::shlib::ClaimDataSourceTls(impl);
    }
  }

  void TearDown() override {
    perfetto::shlib::ResetForTesting();
    data_source_1.enabled = &perfetto_atomic_false;
    perfetto::shlib::DsImplDestroy(data_source_1.impl);
    data_source_1.impl = nullptr;
    data_source_2.enabled = &perfetto_atomic_false;
    perfetto::shlib::DsImplDestroy(data_source_2.impl);
    data_source_2.impl = nullptr;
    data_source_protovm.enabled = &perfetto_atomic_false;
    perfetto::shlib::DsImplDestroy(data_source_protovm.impl);
    data_source_protovm.impl = nullptr;
  }

  struct Ds2CustomState {
    void* actual;
    SharedLibDataSourceTest* thiz;
  };

  void RegisterDataSource2() {
    struct PerfettoDsParams params = PerfettoDsParamsDefault();
    params.on_setup_cb = [](struct PerfettoDsImpl* ds_impl,
                            PerfettoDsInstanceIndex inst_id, void* ds_config,
                            size_t ds_config_size, void* user_arg,
                            struct PerfettoDsOnSetupArgs* args) -> void* {
      auto* thiz = static_cast<SharedLibDataSourceTest*>(user_arg);
      return thiz->ds2_callbacks_.OnSetup(ds_impl, inst_id, ds_config,
                                          ds_config_size, thiz->ds2_user_arg_,
                                          args);
    };
    params.on_start_cb = [](struct PerfettoDsImpl* ds_impl,
                            PerfettoDsInstanceIndex inst_id, void* user_arg,
                            void* inst_ctx,
                            struct PerfettoDsOnStartArgs* args) -> void {
      auto* thiz = static_cast<SharedLibDataSourceTest*>(user_arg);
      return thiz->ds2_callbacks_.OnStart(ds_impl, inst_id, thiz->ds2_user_arg_,
                                          inst_ctx, args);
    };
    params.on_stop_cb = [](struct PerfettoDsImpl* ds_impl,
                           PerfettoDsInstanceIndex inst_id, void* user_arg,
                           void* inst_ctx, struct PerfettoDsOnStopArgs* args) {
      auto* thiz = static_cast<SharedLibDataSourceTest*>(user_arg);
      return thiz->ds2_callbacks_.OnStop(ds_impl, inst_id, thiz->ds2_user_arg_,
                                         inst_ctx, args);
    };
    params.on_destroy_cb = [](struct PerfettoDsImpl* ds_impl, void* user_arg,
                              void* inst_ctx) -> void {
      auto* thiz = static_cast<SharedLibDataSourceTest*>(user_arg);
      thiz->ds2_callbacks_.OnDestroy(ds_impl, thiz->ds2_user_arg_, inst_ctx);
    };
    params.on_flush_cb =
        [](struct PerfettoDsImpl* ds_impl, PerfettoDsInstanceIndex inst_id,
           void* user_arg, void* inst_ctx, struct PerfettoDsOnFlushArgs* args) {
          auto* thiz = static_cast<SharedLibDataSourceTest*>(user_arg);
          return thiz->ds2_callbacks_.OnFlush(
              ds_impl, inst_id, thiz->ds2_user_arg_, inst_ctx, args);
        };
    params.will_clear_incremental_state_cb =
        [](struct PerfettoDsImpl* ds_impl, PerfettoDsInstanceIndex inst_id,
           void* user_arg, void* inst_ctx,
           struct PerfettoDsWillClearIncrementalStateArgs* args) {
          auto* thiz = static_cast<SharedLibDataSourceTest*>(user_arg);
          thiz->ds2_callbacks_.WillClearIncrementalState(
              ds_impl, inst_id, thiz->ds2_user_arg_, inst_ctx, args);
        };
    params.on_create_tls_cb =
        [](struct PerfettoDsImpl* ds_impl, PerfettoDsInstanceIndex inst_id,
           struct PerfettoDsTracerImpl* tracer, void* user_arg) -> void* {
      auto* thiz = static_cast<SharedLibDataSourceTest*>(user_arg);
      auto* state = new Ds2CustomState();
      state->thiz = thiz;
      state->actual = thiz->ds2_callbacks_.OnCreateTls(ds_impl, inst_id, tracer,
                                                       thiz->ds2_user_arg_);
      return state;
    };
    params.on_delete_tls_cb = [](void* ptr) {
      auto* state = static_cast<Ds2CustomState*>(ptr);
      state->thiz->ds2_callbacks_.OnDeleteTls(state->actual);
      delete state;
    };
    params.on_create_incr_cb =
        [](struct PerfettoDsImpl* ds_impl, PerfettoDsInstanceIndex inst_id,
           struct PerfettoDsTracerImpl* tracer, void* user_arg) -> void* {
      auto* thiz = static_cast<SharedLibDataSourceTest*>(user_arg);
      auto* state = new Ds2CustomState();
      state->thiz = thiz;
      state->actual = thiz->ds2_callbacks_.OnCreateIncr(
          ds_impl, inst_id, tracer, thiz->ds2_user_arg_);
      return state;
    };
    params.on_delete_incr_cb = [](void* ptr) {
      auto* state = static_cast<Ds2CustomState*>(ptr);
      state->thiz->ds2_callbacks_.OnDeleteIncr(state->actual);
      delete state;
    };
    params.on_clear_incr_cb = [](void* ptr, void* user_arg) -> bool {
      auto* state = static_cast<Ds2CustomState*>(ptr);
      return state->thiz->ds2_callbacks_.OnClearIncr(state->actual, user_arg);
    };
    params.user_arg = this;
    PerfettoDsRegister(&data_source_2, kDataSourceName2, params);
  }

  void* Ds2ActualCustomState(void* ptr) {
    auto* state = static_cast<Ds2CustomState*>(ptr);
    return state->actual;
  }

  void RegisterDataSourceProtoVm() {
    struct PerfettoDsParams params = PerfettoDsParamsDefault();
    params.protovm_program = kProtoVmProgram;
    params.protovm_program_size = sizeof(kProtoVmProgram);
    PerfettoDsRegister(&data_source_protovm, kDataSourceNameProtoVm, params);
  }

  NiceMock<MockDs2Callbacks> ds2_callbacks_;
  void* ds2_user_arg_ = kDataSource2UserArg;
};

// Writes a v2 packet with a nested message that spans several chunks.
// The payload is 2000 bytes and a chunk is 256, so the nested message must
// cross chunk boundaries. The trace reader should get the same packet back as
// standard protobuf.
TEST_F(SharedLibDataSourceTest, TracingV2RoundTrip) {
  WaitableEvent started;
  EXPECT_CALL(ds2_callbacks_, OnStart(_, _, _, _, _)).WillOnce([&started] {
    started.Notify();
  });
  auto session = TracingSession::Builder()
                     .set_data_source_name(kDataSourceName2)
                     .set_v2_probability(100)
                     .Build();
  started.WaitForNotification();
  bool wrote = false;
  WaitableEvent flushed;
  std::string payload(2000, 'v');
  PERFETTO_DS_TRACE(data_source_2, ctx) {
    wrote = true;
    PerfettoDsRootTracePacket packet;
    PerfettoDsTracerPacketBegin(&ctx, &packet);
    EXPECT_EQ(packet.msg.msg.encoding, PERFETTO_PB_MSG_ENCODING_PROTO_GROUP);
    perfetto_protos_TestEvent event;
    perfetto_protos_TracePacket_begin_for_testing(&packet.msg, &event);
    perfetto_protos_TestEvent_TestPayload nested;
    perfetto_protos_TestEvent_begin_payload(&event, &nested);
    perfetto_protos_TestEvent_TestPayload_set_str(&nested, payload.data(),
                                                  payload.size());
    perfetto_protos_TestEvent_end_payload(&event, &nested);
    perfetto_protos_TracePacket_end_for_testing(&packet.msg, &event);
    PerfettoDsTracerPacketEnd(&ctx, &packet);
    PerfettoDsTracerFlush(
        &ctx, [](void* arg) { static_cast<WaitableEvent*>(arg)->Notify(); },
        &flushed);
  }
  ASSERT_TRUE(wrote);
  flushed.WaitForNotification();
  ASSERT_TRUE(session.FlushBlocking(5000));
  session.StopBlocking();
  bool found = false;
  auto trace = session.ReadBlocking();
  for (auto trace_field : FieldView(trace)) {
    IdFieldView events(trace_field,
                       perfetto_protos_TracePacket_for_testing_field_number);
    if (events.size() == 0)
      continue;
    found = true;
    EXPECT_THAT(FieldView(events.front()),
                ElementsAre(PbField(
                    perfetto_protos_TestEvent_payload_field_number,
                    MsgField(ElementsAre(PbField(
                        perfetto_protos_TestEvent_TestPayload_str_field_number,
                        StringField(payload)))))));
  }
  EXPECT_TRUE(found);
}

TEST_F(SharedLibDataSourceTest, DisabledNotExecuted) {
  bool executed = false;

  PERFETTO_DS_TRACE(data_source_1, ctx) {
    executed = true;
  }

  EXPECT_FALSE(executed);
}

TEST_F(SharedLibDataSourceTest, EnabledOnce) {
  size_t executed = 0;
  TracingSession tracing_session =
      TracingSession::Builder().set_data_source_name(kDataSourceName1).Build();

  PERFETTO_DS_TRACE(data_source_1, ctx) {
    executed++;
  }

  EXPECT_EQ(executed, 1u);
}

TEST_F(SharedLibDataSourceTest, EnabledTwice) {
  size_t executed = 0;
  TracingSession tracing_session1 =
      TracingSession::Builder().set_data_source_name(kDataSourceName1).Build();
  TracingSession tracing_session2 =
      TracingSession::Builder().set_data_source_name(kDataSourceName1).Build();

  PERFETTO_DS_TRACE(data_source_1, ctx) {
    executed++;
  }

  EXPECT_EQ(executed, 2u);
}

TEST_F(SharedLibDataSourceTest, Serialization) {
  TracingSession tracing_session =
      TracingSession::Builder().set_data_source_name(kDataSourceName1).Build();

  PERFETTO_DS_TRACE(data_source_1, ctx) {
    struct PerfettoDsRootTracePacket trace_packet;
    PerfettoDsTracerPacketBegin(&ctx, &trace_packet);

    {
      struct perfetto_protos_TestEvent for_testing;
      perfetto_protos_TracePacket_begin_for_testing(&trace_packet.msg,
                                                    &for_testing);
      {
        struct perfetto_protos_TestEvent_TestPayload payload;
        perfetto_protos_TestEvent_begin_payload(&for_testing, &payload);
        perfetto_protos_TestEvent_TestPayload_set_cstr_str(&payload,
                                                           "ABCDEFGH");
        perfetto_protos_TestEvent_end_payload(&for_testing, &payload);
      }
      perfetto_protos_TracePacket_end_for_testing(&trace_packet.msg,
                                                  &for_testing);
    }
    PerfettoDsTracerPacketEnd(&ctx, &trace_packet);
  }

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  bool found_for_testing = false;
  for (struct PerfettoPbDecoderField trace_field : FieldView(data)) {
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView for_testing(
        trace_field, perfetto_protos_TracePacket_for_testing_field_number);
    ASSERT_TRUE(for_testing.ok());
    if (for_testing.size() == 0) {
      continue;
    }
    found_for_testing = true;
    ASSERT_EQ(for_testing.size(), 1u);
    ASSERT_THAT(FieldView(for_testing.front()),
                ElementsAre(PbField(
                    perfetto_protos_TestEvent_payload_field_number,
                    MsgField(ElementsAre(PbField(
                        perfetto_protos_TestEvent_TestPayload_str_field_number,
                        StringField("ABCDEFGH")))))));
  }
  EXPECT_TRUE(found_for_testing);
}

TEST_F(SharedLibDataSourceTest, Break) {
  TracingSession tracing_session1 =
      TracingSession::Builder().set_data_source_name(kDataSourceName1).Build();
  TracingSession tracing_session2 =
      TracingSession::Builder().set_data_source_name(kDataSourceName1).Build();

  PERFETTO_DS_TRACE(data_source_1, ctx) {
    struct PerfettoDsRootTracePacket trace_packet;
    PerfettoDsTracerPacketBegin(&ctx, &trace_packet);

    {
      struct perfetto_protos_TestEvent for_testing;
      perfetto_protos_TracePacket_begin_for_testing(&trace_packet.msg,
                                                    &for_testing);
      perfetto_protos_TracePacket_end_for_testing(&trace_packet.msg,
                                                  &for_testing);
    }
    PerfettoDsTracerPacketEnd(&ctx, &trace_packet);
    // Break: the packet will be emitted only on the first data source instance
    // and therefore will not show up on `tracing_session2`.
    PERFETTO_DS_TRACE_BREAK(data_source_1, ctx);
  }

  tracing_session1.StopBlocking();
  std::vector<uint8_t> data1 = tracing_session1.ReadBlocking();
  EXPECT_THAT(
      FieldView(data1),
      Contains(PbField(perfetto_protos_Trace_packet_field_number,
                       MsgField(Contains(PbField(
                           perfetto_protos_TracePacket_for_testing_field_number,
                           MsgField(_)))))));
  tracing_session2.StopBlocking();
  std::vector<uint8_t> data2 = tracing_session2.ReadBlocking();
  EXPECT_THAT(
      FieldView(data2),
      Each(PbField(
          perfetto_protos_Trace_packet_field_number,
          MsgField(Not(Contains(PbField(
              perfetto_protos_TracePacket_for_testing_field_number, _)))))));
}

TEST_F(SharedLibDataSourceTest, FlushCb) {
  TracingSession tracing_session =
      TracingSession::Builder().set_data_source_name(kDataSourceName1).Build();
  WaitableEvent notification;

  PERFETTO_DS_TRACE(data_source_1, ctx) {
    PerfettoDsTracerFlush(
        &ctx,
        [](void* p_notification) {
          static_cast<WaitableEvent*>(p_notification)->Notify();
        },
        &notification);
  }

  notification.WaitForNotification();
  EXPECT_TRUE(notification.IsNotified());
}

TEST_F(SharedLibDataSourceTest, DropCount) {
  TracingSession tracing_session =
      TracingSession::Builder().set_data_source_name(kDataSourceName2).Build();
  WaitableEvent on_flush_started;
  WaitableEvent on_flush_unblocked;
  EXPECT_CALL(ds2_callbacks_, OnFlush(_, _, _, _, _))
      .WillOnce([&] {
        on_flush_started.Notify();
        on_flush_unblocked.WaitForNotification();
      })
      .WillRepeatedly([] {});

  // Block the internal perfetto thread inside the OnFlush callback. The
  // in-process tracing service runs on the same thread, so it cannot free
  // shared memory buffer chunks while blocked: writing enough data below is
  // guaranteed to exhaust the buffer and cause data loss.
  PerfettoTracingSessionFlushAsync(tracing_session.session(), 0, nullptr,
                                   nullptr);
  on_flush_started.WaitForNotification();

  uint64_t initial_drop_count = 0;
  uint64_t final_drop_count = 0;
  PERFETTO_DS_TRACE(data_source_2, ctx) {
    initial_drop_count = PerfettoDsTracerGetDropCount(&ctx);
    // Write way more data than the shared memory buffer can hold (the default
    // shared memory buffer size is 256 KiB).
    std::string large_str(1024, 'x');
    for (size_t i = 0; i < 2048; i++) {
      struct PerfettoDsRootTracePacket trace_packet;
      PerfettoDsTracerPacketBegin(&ctx, &trace_packet);
      {
        struct perfetto_protos_TestEvent for_testing;
        perfetto_protos_TracePacket_begin_for_testing(&trace_packet.msg,
                                                      &for_testing);
        {
          struct perfetto_protos_TestEvent_TestPayload payload;
          perfetto_protos_TestEvent_begin_payload(&for_testing, &payload);
          perfetto_protos_TestEvent_TestPayload_set_cstr_str(&payload,
                                                             large_str.c_str());
          perfetto_protos_TestEvent_end_payload(&for_testing, &payload);
        }
        perfetto_protos_TracePacket_end_for_testing(&trace_packet.msg,
                                                    &for_testing);
      }
      PerfettoDsTracerPacketEnd(&ctx, &trace_packet);
    }
    final_drop_count = PerfettoDsTracerGetDropCount(&ctx);
  }
  on_flush_unblocked.Notify();
  tracing_session.StopBlocking();

  EXPECT_EQ(initial_drop_count, 0u);
  EXPECT_GT(final_drop_count, 0u);
}

TEST_F(SharedLibDataSourceTest, LifetimeCallbacks) {
  void* const kInstancePtr = reinterpret_cast<void*>(0x44);
  testing::InSequence seq;
  PerfettoDsInstanceIndex setup_inst, start_inst, stop_inst;
  EXPECT_CALL(ds2_callbacks_, OnSetup(_, _, _, _, kDataSource2UserArg, _))
      .WillOnce(DoAll(SaveArg<1>(&setup_inst), Return(kInstancePtr)));
  EXPECT_CALL(ds2_callbacks_,
              OnStart(_, _, kDataSource2UserArg, kInstancePtr, _))
      .WillOnce(SaveArg<1>(&start_inst));

  TracingSession tracing_session =
      TracingSession::Builder().set_data_source_name(kDataSourceName2).Build();

  EXPECT_CALL(ds2_callbacks_,
              OnStop(_, _, kDataSource2UserArg, kInstancePtr, _))
      .WillOnce(SaveArg<1>(&stop_inst));
  EXPECT_CALL(ds2_callbacks_, OnDestroy(_, kDataSource2UserArg, kInstancePtr));

  tracing_session.StopBlocking();

  EXPECT_EQ(setup_inst, start_inst);
  EXPECT_EQ(setup_inst, stop_inst);
}

TEST_F(SharedLibDataSourceTest, StopDone) {
  TracingSession tracing_session =
      TracingSession::Builder().set_data_source_name(kDataSourceName2).Build();

  WaitableEvent stop_called;
  struct PerfettoDsAsyncStopper* stopper;

  EXPECT_CALL(ds2_callbacks_, OnStop(_, _, kDataSource2UserArg, _, _))
      .WillOnce([&](struct PerfettoDsImpl*, PerfettoDsInstanceIndex, void*,
                    void*, struct PerfettoDsOnStopArgs* args) {
        stopper = PerfettoDsOnStopArgsPostpone(args);
        stop_called.Notify();
      });

  std::thread t([&]() { tracing_session.StopBlocking(); });

  stop_called.WaitForNotification();

  PERFETTO_DS_TRACE(data_source_2, ctx) {
    struct PerfettoDsRootTracePacket trace_packet;
    PerfettoDsTracerPacketBegin(&ctx, &trace_packet);

    {
      struct perfetto_protos_TestEvent for_testing;
      perfetto_protos_TracePacket_begin_for_testing(&trace_packet.msg,
                                                    &for_testing);
      {
        struct perfetto_protos_TestEvent_TestPayload payload;
        perfetto_protos_TestEvent_begin_payload(&for_testing, &payload);
        perfetto_protos_TestEvent_TestPayload_set_cstr_str(&payload,
                                                           "After stop");
        perfetto_protos_TestEvent_end_payload(&for_testing, &payload);
      }
      perfetto_protos_TracePacket_end_for_testing(&trace_packet.msg,
                                                  &for_testing);
    }
    PerfettoDsTracerPacketEnd(&ctx, &trace_packet);
  }

  PerfettoDsStopDone(stopper);

  t.join();

  PERFETTO_DS_TRACE(data_source_2, ctx) {
    // After the postponed stop has been acknowledged, this should not be
    // executed.
    ADD_FAILURE();
  }

  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  EXPECT_THAT(
      FieldView(data),
      Contains(PbField(
          perfetto_protos_Trace_packet_field_number,
          MsgField(Contains(PbField(
              perfetto_protos_TracePacket_for_testing_field_number,
              MsgField(Contains(PbField(
                  perfetto_protos_TestEvent_payload_field_number,
                  MsgField(ElementsAre(PbField(
                      perfetto_protos_TestEvent_TestPayload_str_field_number,
                      StringField("After stop")))))))))))));
}

TEST_F(SharedLibDataSourceTest, FlushDone) {
  TracingSession tracing_session =
      TracingSession::Builder().set_data_source_name(kDataSourceName2).Build();

  WaitableEvent flush_called;
  WaitableEvent flush_done;
  struct PerfettoDsAsyncFlusher* flusher;

  EXPECT_CALL(ds2_callbacks_, OnFlush(_, _, kDataSource2UserArg, _, _))
      .WillOnce([&](struct PerfettoDsImpl*, PerfettoDsInstanceIndex, void*,
                    void*, struct PerfettoDsOnFlushArgs* args) {
        flusher = PerfettoDsOnFlushArgsPostpone(args);
        flush_called.Notify();
      });

  std::thread t([&]() {
    tracing_session.FlushBlocking(/*timeout_ms=*/10000);
    flush_done.Notify();
  });

  flush_called.WaitForNotification();
  EXPECT_FALSE(flush_done.IsNotified());
  PerfettoDsFlushDone(flusher);
  flush_done.WaitForNotification();

  t.join();
}

TEST_F(SharedLibDataSourceTest, FlushReason) {
  TracingSession tracing_session =
      TracingSession::Builder().set_data_source_name(kDataSourceName2).Build();

  uint64_t reason = PERFETTO_DS_FLUSH_REASON_UNKNOWN;
  WaitableEvent flush_called;

  EXPECT_CALL(ds2_callbacks_, OnFlush(_, _, kDataSource2UserArg, _, _))
      .WillOnce([&](struct PerfettoDsImpl*, PerfettoDsInstanceIndex, void*,
                    void*, struct PerfettoDsOnFlushArgs* args) {
        reason = PerfettoDsOnFlushArgsGetReason(args);
        flush_called.Notify();
      });

  tracing_session.FlushBlocking(/*timeout_ms=*/10000);
  flush_called.WaitForNotification();
  EXPECT_EQ(reason, static_cast<uint64_t>(PERFETTO_DS_FLUSH_REASON_EXPLICIT));
}

TEST_F(SharedLibDataSourceTest, FlushCloneTarget) {
  EXPECT_EQ(PerfettoDsOnFlushArgsGetCloneTarget(nullptr),
            static_cast<uint64_t>(PERFETTO_DS_FLUSH_CLONE_TARGET_UNKNOWN));

  struct FakeFlushArgs : public perfetto::DataSourceBase::FlushArgs {
    std::function<void()> HandleFlushAsynchronously() const override {
      return [] {};
    }
  };
  FakeFlushArgs unknown_args;
  unknown_args.flush_flags =
      perfetto::FlushFlags(perfetto::FlushFlags::Initiator::kTraced,
                           perfetto::FlushFlags::Reason::kTraceClone,
                           perfetto::FlushFlags::CloneTarget::kUnknown);
  EXPECT_EQ(PerfettoDsOnFlushArgsGetCloneTarget(
                reinterpret_cast<struct PerfettoDsOnFlushArgs*>(&unknown_args)),
            static_cast<uint64_t>(PERFETTO_DS_FLUSH_CLONE_TARGET_UNKNOWN));

  FakeFlushArgs bugreport_args;
  bugreport_args.flush_flags =
      perfetto::FlushFlags(perfetto::FlushFlags::Initiator::kTraced,
                           perfetto::FlushFlags::Reason::kTraceClone,
                           perfetto::FlushFlags::CloneTarget::kBugreport);
  EXPECT_EQ(
      PerfettoDsOnFlushArgsGetCloneTarget(
          reinterpret_cast<struct PerfettoDsOnFlushArgs*>(&bugreport_args)),
      static_cast<uint64_t>(PERFETTO_DS_FLUSH_CLONE_TARGET_BUGREPORT));
}

TEST_F(SharedLibDataSourceTest, ThreadLocalState) {
  bool ignored = false;
  void* const kTlsPtr = &ignored;
  TracingSession tracing_session =
      TracingSession::Builder().set_data_source_name(kDataSourceName2).Build();

  EXPECT_CALL(ds2_callbacks_, OnCreateTls).WillOnce(Return(kTlsPtr));

  void* tls_state = nullptr;
  PERFETTO_DS_TRACE(data_source_2, ctx) {
    tls_state = PerfettoDsGetCustomTls(&data_source_2, &ctx);
  }
  EXPECT_EQ(Ds2ActualCustomState(tls_state), kTlsPtr);

  tracing_session.StopBlocking();

  EXPECT_CALL(ds2_callbacks_, OnDeleteTls(kTlsPtr));

  // The OnDelete callback will be called by
  // DestroyStoppedTraceWritersForCurrentThread(). One way to trigger that is to
  // trace with another data source.
  TracingSession tracing_session_1 =
      TracingSession::Builder().set_data_source_name(kDataSourceName1).Build();
  PERFETTO_DS_TRACE(data_source_1, ctx) {}
}

TEST_F(SharedLibDataSourceTest, IncrementalState) {
  bool ignored = false;
  void* const kIncrPtr = &ignored;
  TracingSession tracing_session =
      TracingSession::Builder().set_data_source_name(kDataSourceName2).Build();

  EXPECT_CALL(ds2_callbacks_, OnCreateIncr).WillOnce(Return(kIncrPtr));

  void* tls_state = nullptr;
  PERFETTO_DS_TRACE(data_source_2, ctx) {
    tls_state = PerfettoDsGetIncrementalState(&data_source_2, &ctx);
  }
  EXPECT_EQ(Ds2ActualCustomState(tls_state), kIncrPtr);

  tracing_session.StopBlocking();

  EXPECT_CALL(ds2_callbacks_, OnDeleteIncr(kIncrPtr));

  // The OnDelete callback will be called by
  // DestroyStoppedTraceWritersForCurrentThread(). One way to trigger that is to
  // trace with another data source.
  TracingSession tracing_session_1 =
      TracingSession::Builder().set_data_source_name(kDataSourceName1).Build();
  PERFETTO_DS_TRACE(data_source_1, ctx) {}
}

TEST_F(SharedLibDataSourceTest, IncrementalStateClearSuccess) {
  bool ignored = false;
  void* const kIncrPtr = &ignored;
  WaitableEvent clear_notification;

  EXPECT_CALL(ds2_callbacks_, OnCreateIncr).WillOnce(Return(kIncrPtr));

  // Set up expectation that clear will be called and will return true.
  // It may be called multiple times since clear_period_ms keeps firing
  // (including potentially during the very first trace point if the periodic
  // timer fires between PopulateTlsInst and PerfettoDsGetIncrementalState).
  EXPECT_CALL(ds2_callbacks_, OnClearIncr(kIncrPtr, _))
      .WillRepeatedly([&clear_notification](void*, void*) {
        clear_notification.Notify();
        return true;
      });

  // OnDeleteIncr should NOT be called because clear succeeded
  EXPECT_CALL(ds2_callbacks_, OnDeleteIncr).Times(0);

  // Create tracing session with periodic incremental state clearing
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name(kDataSourceName2)
                                       .set_clear_period_ms(10)
                                       .Build();

  // Get incremental state - this should create it
  void* tls_state = nullptr;
  PERFETTO_DS_TRACE(data_source_2, ctx) {
    tls_state = PerfettoDsGetIncrementalState(&data_source_2, &ctx);
  }
  EXPECT_EQ(Ds2ActualCustomState(tls_state), kIncrPtr);

  // Wait for at least one clear period to elapse, then access the incremental
  // state which will trigger the clear callback.
  perfetto::base::SleepMicroseconds(15 * 1000);  // 15ms = 1.5x clear_period_ms

  // Access the incremental state multiple times to ensure clearing is triggered
  constexpr size_t kMaxLoops = 10;
  for (size_t i = 0; i < kMaxLoops && !clear_notification.IsNotified(); i++) {
    PERFETTO_DS_TRACE(data_source_2, ctx) {
      PerfettoDsGetIncrementalState(&data_source_2, &ctx);
    }
    perfetto::base::SleepMicroseconds(10 * 1000);
  }

  ASSERT_TRUE(clear_notification.IsNotified())
      << "OnClearIncr was never called";

  // The incremental state should be cleared (not recreated) so we should get
  // the same pointer back
  void* tls_state_after_clear = nullptr;
  PERFETTO_DS_TRACE(data_source_2, ctx) {
    tls_state_after_clear = PerfettoDsGetIncrementalState(&data_source_2, &ctx);
  }
  EXPECT_EQ(Ds2ActualCustomState(tls_state_after_clear), kIncrPtr);

  tracing_session.StopBlocking();

  // Cleanup: OnDeleteIncr should be called when we trace with another data
  // source
  EXPECT_CALL(ds2_callbacks_, OnDeleteIncr(kIncrPtr));
  TracingSession tracing_session_1 =
      TracingSession::Builder().set_data_source_name(kDataSourceName1).Build();
  PERFETTO_DS_TRACE(data_source_1, ctx) {}
}

TEST_F(SharedLibDataSourceTest, WillClearIncrementalStateCallback) {
  void* const kInstCtx = reinterpret_cast<void*>(0x444);
  WaitableEvent clear_notification;

  EXPECT_CALL(ds2_callbacks_, OnSetup(data_source_2.impl, _, _, _,
                                      kDataSource2UserArg, nullptr))
      .WillOnce(Return(kInstCtx));
  EXPECT_CALL(ds2_callbacks_,
              WillClearIncrementalState(data_source_2.impl, _,
                                        kDataSource2UserArg, kInstCtx, nullptr))
      .WillRepeatedly([&clear_notification](
                          struct PerfettoDsImpl*, PerfettoDsInstanceIndex,
                          void*, void*,
                          struct PerfettoDsWillClearIncrementalStateArgs*) {
        PERFETTO_DS_TRACE(data_source_2, ctx) {
          struct PerfettoDsRootTracePacket trace_packet;
          PerfettoDsTracerPacketBegin(&ctx, &trace_packet);
          perfetto_protos_TracePacket_set_timestamp(&trace_packet.msg, 42);
          PerfettoDsTracerPacketEnd(&ctx, &trace_packet);
        }
        clear_notification.Notify();
      });

  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name(kDataSourceName2)
                                       .set_clear_period_ms(10)
                                       .Build();

  ASSERT_TRUE(clear_notification.WaitForNotification());
  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  EXPECT_THAT(
      FieldView(data),
      Contains(PbField(perfetto_protos_Trace_packet_field_number,
                       MsgField(Contains(PbField(
                           perfetto_protos_TracePacket_timestamp_field_number,
                           VarIntField(42)))))));
}

TEST_F(SharedLibDataSourceTest, IncrementalStateClearFailure) {
  bool ignored1 = false;
  bool ignored2 = false;
  void* const kIncrPtr1 = &ignored1;
  void* const kIncrPtr2 = &ignored2;
  WaitableEvent clear_notification;
  bool should_fail_clear = false;

  // First creation returns kIncrPtr1; subsequent recreations after failed clear
  // return kIncrPtr2.
  EXPECT_CALL(ds2_callbacks_, OnCreateIncr)
      .WillOnce(Return(kIncrPtr1))
      .WillRepeatedly(Return(kIncrPtr2));

  // If a clear happens during the initial trace point (before should_fail_clear
  // is set), succeed so the initial pointer remains kIncrPtr1. Once
  // should_fail_clear is true, return false to trigger destruction and
  // recreation with kIncrPtr2.
  EXPECT_CALL(ds2_callbacks_, OnClearIncr(kIncrPtr1, _))
      .WillRepeatedly([&clear_notification, &should_fail_clear](void*, void*) {
        if (!should_fail_clear) {
          return true;
        }
        clear_notification.Notify();
        return false;  // Clear failed
      });

  // OnDeleteIncr SHOULD be called once for kIncrPtr1 when clear returns false
  EXPECT_CALL(ds2_callbacks_, OnDeleteIncr(kIncrPtr1));

  // OnClearIncr may be called again with the new pointer
  EXPECT_CALL(ds2_callbacks_, OnClearIncr(kIncrPtr2, _))
      .WillRepeatedly(Return(true));

  // Create tracing session with periodic incremental state clearing
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name(kDataSourceName2)
                                       .set_clear_period_ms(10)
                                       .Build();

  // Get incremental state - this should create it
  void* tls_state = nullptr;
  PERFETTO_DS_TRACE(data_source_2, ctx) {
    tls_state = PerfettoDsGetIncrementalState(&data_source_2, &ctx);
  }
  EXPECT_EQ(Ds2ActualCustomState(tls_state), kIncrPtr1);
  should_fail_clear = true;

  // Wait for at least one clear period to elapse, then access the incremental
  // state which will trigger the clear callback.
  perfetto::base::SleepMicroseconds(15 * 1000);  // 15ms = 1.5x clear_period_ms

  // Access the incremental state multiple times to ensure clearing is triggered
  constexpr size_t kMaxLoops = 10;
  for (size_t i = 0; i < kMaxLoops && !clear_notification.IsNotified(); i++) {
    PERFETTO_DS_TRACE(data_source_2, ctx) {
      PerfettoDsGetIncrementalState(&data_source_2, &ctx);
    }
    perfetto::base::SleepMicroseconds(10 * 1000);
  }

  ASSERT_TRUE(clear_notification.IsNotified())
      << "OnClearIncr was never called";

  // The incremental state should be recreated, so we should get a new pointer
  void* tls_state_after_clear = nullptr;
  PERFETTO_DS_TRACE(data_source_2, ctx) {
    tls_state_after_clear = PerfettoDsGetIncrementalState(&data_source_2, &ctx);
  }
  EXPECT_EQ(Ds2ActualCustomState(tls_state_after_clear), kIncrPtr2);
  EXPECT_NE(kIncrPtr1, kIncrPtr2);

  tracing_session.StopBlocking();

  // Cleanup: OnDeleteIncr should be called for the recreated state
  EXPECT_CALL(ds2_callbacks_, OnDeleteIncr(kIncrPtr2));
  TracingSession tracing_session_1 =
      TracingSession::Builder().set_data_source_name(kDataSourceName1).Build();
  PERFETTO_DS_TRACE(data_source_1, ctx) {}
}

TEST_F(SharedLibDataSourceTest, GetInstanceLockedSuccess) {
  bool ignored = false;
  void* const kInstancePtr = &ignored;
  EXPECT_CALL(ds2_callbacks_, OnSetup(_, _, _, _, kDataSource2UserArg, _))
      .WillOnce(Return(kInstancePtr));
  TracingSession tracing_session =
      TracingSession::Builder().set_data_source_name(kDataSourceName2).Build();

  void* arg = nullptr;
  PERFETTO_DS_TRACE(data_source_2, ctx) {
    arg = PerfettoDsImplGetInstanceLocked(data_source_2.impl, ctx.impl.inst_id);
    if (arg) {
      PerfettoDsImplReleaseInstanceLocked(data_source_2.impl, ctx.impl.inst_id);
    }
  }

  EXPECT_EQ(arg, kInstancePtr);
}

TEST_F(SharedLibDataSourceTest, GetInstanceLockedFailure) {
  bool ignored = false;
  void* const kInstancePtr = &ignored;
  EXPECT_CALL(ds2_callbacks_, OnSetup(_, _, _, _, kDataSource2UserArg, _))
      .WillOnce(Return(kInstancePtr));
  TracingSession tracing_session =
      TracingSession::Builder().set_data_source_name(kDataSourceName2).Build();

  WaitableEvent inside_tracing;
  WaitableEvent stopped;

  std::thread t([&] {
    PERFETTO_DS_TRACE(data_source_2, ctx) {
      inside_tracing.Notify();
      stopped.WaitForNotification();
      void* arg =
          PerfettoDsImplGetInstanceLocked(data_source_2.impl, ctx.impl.inst_id);
      if (arg) {
        PerfettoDsImplReleaseInstanceLocked(data_source_2.impl,
                                            ctx.impl.inst_id);
      }
      EXPECT_THAT(arg, IsNull());
    }
  });

  inside_tracing.WaitForNotification();
  tracing_session.StopBlocking();
  stopped.Notify();
  t.join();
}

// Regression test for a `PerfettoDsImplReleaseInstanceLocked()`. Under very
// specific circumstances, that depends on the implementation details of
// `TracingMuxerImpl`, the following events can happen:
// * `PerfettoDsImplGetInstanceLocked()` is called after
//   `TracingMuxerImpl::StopDataSource_AsyncBeginImpl`, but before
//   `TracingMuxerImpl::StopDataSource_AsyncEnd`.
//   `PerfettoDsImplGetInstanceLocked()` succeeds and returns a valid instance.
// * `TracingMuxerImpl::StopDataSource_AsyncEnd()` is called.
//   `DataSourceStaticState::valid_instances` is reset.
// * `PerfettoDsImplReleaseInstanceLocked()` is called.
//
// In this case `PerfettoDsImplReleaseInstanceLocked()` should work even though
// the instance is not there in the valid_instances bitmap anymore.
//
// In order to reproduce the specific failure, the test makes assumptions about
// the internal implementation (that valid_instance is changed outside of the
// lock). If that were to change and the test would fail, the test should be
// changed/deleted.
TEST_F(SharedLibDataSourceTest, GetInstanceLockedStopBeforeRelease) {
  bool ignored = false;
  void* const kInstancePtr = &ignored;
  EXPECT_CALL(ds2_callbacks_, OnSetup(_, _, _, _, kDataSource2UserArg, _))
      .WillOnce(Return(kInstancePtr));
  TracingSession tracing_session =
      TracingSession::Builder().set_data_source_name(kDataSourceName2).Build();

  WaitableEvent inside_tracing;
  WaitableEvent stopping;
  WaitableEvent locked;
  WaitableEvent fully_stopped;

  std::thread t([&] {
    PERFETTO_DS_TRACE(data_source_2, ctx) {
      inside_tracing.Notify();
      stopping.WaitForNotification();
      void* arg =
          PerfettoDsImplGetInstanceLocked(data_source_2.impl, ctx.impl.inst_id);
      EXPECT_EQ(arg, kInstancePtr);
      locked.Notify();
      fully_stopped.WaitForNotification();
      if (arg) {
        PerfettoDsImplReleaseInstanceLocked(data_source_2.impl,
                                            ctx.impl.inst_id);
      }
    }
  });

  inside_tracing.WaitForNotification();

  struct PerfettoDsAsyncStopper* stopper = nullptr;

  EXPECT_CALL(ds2_callbacks_, OnStop(_, _, kDataSource2UserArg, _, _))
      .WillOnce([&](struct PerfettoDsImpl*, PerfettoDsInstanceIndex, void*,
                    void*, struct PerfettoDsOnStopArgs* args) {
        stopper = PerfettoDsOnStopArgsPostpone(args);
        stopping.Notify();
      });

  tracing_session.StopAsync();

  locked.WaitForNotification();
  PerfettoDsStopDone(stopper);
  // Wait for PerfettoDsImplTraceIterateBegin to return a nullptr tracer. This
  // means that the valid_instances bitmap has been reset.
  for (;;) {
    PerfettoDsImplTracerIterator iterator =
        PerfettoDsImplTraceIterateBegin(data_source_2.impl);
    if (iterator.tracer == nullptr) {
      break;
    }
    PerfettoDsImplTraceIterateBreak(data_source_2.impl, &iterator);
    std::this_thread::yield();
  }
  fully_stopped.Notify();
  tracing_session.WaitForStopped();
  t.join();
}

TEST_F(SharedLibDataSourceTest, GetTimestamp) {
  struct PerfettoDsTimestamp ts = PerfettoDsGetTimestamp();
  EXPECT_TRUE(ts.clock_id == PERFETTO_DS_CLOCK_MONOTONIC ||
              ts.clock_id == PERFETTO_DS_CLOCK_BOOTTIME);
  EXPECT_GT(ts.value, 0u);

  struct PerfettoTeTimestamp te_ts = PerfettoTeGetTimestamp();
  EXPECT_EQ(te_ts.clock_id, ts.clock_id);
  // Values should be very close as they are taken in quick succession from the
  // same underlying clock. Still, add some slack (10ms) to account for
  // possible preemption between the reads on loaded CI runners.
  EXPECT_NEAR(static_cast<double>(te_ts.value), static_cast<double>(ts.value),
              1e7);
}

TEST_F(SharedLibDataSourceTest, ProtoVm) {
  TracingSession tracing_session =
      TracingSession::Builder()
          .set_data_source_name(kDataSourceNameProtoVm)
          .enable_protovm_config()
          .Build();

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();

  bool found_protovms = false;
  for (struct PerfettoPbDecoderField trace_field : FieldView(data)) {
    if (trace_field.id == perfetto_protos_Trace_packet_field_number) {
      IdFieldView protovms_view(
          trace_field, perfetto_protos_TracePacket_protovms_field_number);
      for (struct PerfettoPbDecoderField protovms_field : protovms_view) {
        IdFieldView instance_view(
            protovms_field,
            perfetto_protos_TracePacket_ProtoVms_instance_field_number);
        for (struct PerfettoPbDecoderField instance_field : instance_view) {
          IdFieldView program_view(
              instance_field,
              perfetto_protos_TracePacket_ProtoVms_Instance_program_field_number);
          for (struct PerfettoPbDecoderField program_field : program_view) {
            std::string actual_bytes(reinterpret_cast<const char*>(
                                         program_field.value.delimited.start),
                                     program_field.value.delimited.len);
            std::string expected_bytes(
                reinterpret_cast<const char*>(kProtoVmProgram),
                sizeof(kProtoVmProgram));
            EXPECT_EQ(actual_bytes, expected_bytes);
            found_protovms = true;
          }
        }
      }
    }
  }
  EXPECT_TRUE(found_protovms);
}

class SharedLibProducerTest : public testing::Test {
 protected:
  void SetUp() override {
    struct PerfettoProducerInitArgs args = PERFETTO_PRODUCER_INIT_ARGS_INIT();
    args.backends = PERFETTO_BACKEND_IN_PROCESS;
    PerfettoProducerInit(args);
  }

  void TearDown() override { perfetto::shlib::ResetForTesting(); }
};

TEST_F(SharedLibProducerTest, ActivateTriggers) {
  struct PerfettoPbMsgWriter writer;
  struct PerfettoHeapBuffer* hb = PerfettoHeapBufferCreate(&writer);

  struct perfetto_protos_TraceConfig cfg;
  PerfettoPbMsgInit(&cfg.msg, &writer);
  {
    struct perfetto_protos_TraceConfig_BufferConfig buffers;
    perfetto_protos_TraceConfig_begin_buffers(&cfg, &buffers);
    perfetto_protos_TraceConfig_BufferConfig_set_size_kb(&buffers, 1024);
    perfetto_protos_TraceConfig_end_buffers(&cfg, &buffers);
  }
  {
    struct perfetto_protos_TraceConfig_TriggerConfig trigger_config;
    perfetto_protos_TraceConfig_begin_trigger_config(&cfg, &trigger_config);
    perfetto_protos_TraceConfig_TriggerConfig_set_trigger_mode(
        &trigger_config,
        perfetto_protos_TraceConfig_TriggerConfig_STOP_TRACING);
    perfetto_protos_TraceConfig_TriggerConfig_set_trigger_timeout_ms(
        &trigger_config, 5000);
    {
      struct perfetto_protos_TraceConfig_TriggerConfig_Trigger trigger;
      perfetto_protos_TraceConfig_TriggerConfig_begin_triggers(&trigger_config,
                                                               &trigger);
      perfetto_protos_TraceConfig_TriggerConfig_Trigger_set_cstr_name(
          &trigger, "trigger1");
      perfetto_protos_TraceConfig_TriggerConfig_end_triggers(&trigger_config,
                                                             &trigger);
    }
    perfetto_protos_TraceConfig_end_trigger_config(&cfg, &trigger_config);
  }
  size_t cfg_size = PerfettoPbMsgWriterGetWrittenSize(&writer);
  std::unique_ptr<uint8_t[]> ser(new uint8_t[cfg_size]);
  PerfettoHeapBufferCopyInto(hb, &writer, ser.get(), cfg_size);
  PerfettoHeapBufferDestroy(hb, &writer);

  struct PerfettoTracingSessionImpl* ts =
      PerfettoTracingSessionCreate(PERFETTO_BACKEND_IN_PROCESS);

  ASSERT_TRUE(PerfettoTracingSessionSetup(ts, ser.get(), cfg_size, -1));

  PerfettoTracingSessionStartBlocking(ts);
  TracingSession tracing_session = TracingSession::Adopt(ts);

  const char* triggers[3];
  triggers[0] = "trigger0";
  triggers[1] = "trigger1";
  triggers[2] = nullptr;
  PerfettoProducerActivateTriggers(triggers, 10000);

  tracing_session.WaitForStopped();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  EXPECT_THAT(FieldView(data),
              Contains(PbField(
                  perfetto_protos_Trace_packet_field_number,
                  MsgField(Contains(PbField(
                      perfetto_protos_TracePacket_trigger_field_number,
                      MsgField(Contains(PbField(
                          perfetto_protos_Trigger_trigger_name_field_number,
                          StringField("trigger1"))))))))));
}

TEST(SharedLibNonInitializedTest, DataSourceTrace) {
  EXPECT_FALSE(PERFETTO_ATOMIC_LOAD(data_source_1.enabled));

  bool executed = false;

  PERFETTO_DS_TRACE(data_source_1, ctx) {
    executed = true;
  }

  EXPECT_FALSE(executed);
}

TEST(SharedLibNonInitializedTest, TeMacro) {
  EXPECT_FALSE(std::atomic_load(cat1.enabled));
  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT(""));
}

TEST(SharedLibNonInitializedTest, SessionCreateReturnsNull) {
  EXPECT_EQ(PerfettoTracingSessionCreate(PERFETTO_BACKEND_IN_PROCESS), nullptr);
}

class SharedLibTrackEventTest : public testing::Test {
 protected:
  void SetUp() override {
    struct PerfettoProducerInitArgs args = PERFETTO_PRODUCER_INIT_ARGS_INIT();
    args.backends = PERFETTO_BACKEND_IN_PROCESS;
    PerfettoProducerInit(args);
    PerfettoTeInit();
    PERFETTO_TE_REGISTER_CATEGORIES(TEST_CATEGORIES);
  }

  void TearDown() override {
    PERFETTO_TE_UNREGISTER_CATEGORIES(TEST_CATEGORIES);
    perfetto::shlib::ResetForTesting();
  }
};

// Copies values, so callers can release trace buffers after decoding.
std::vector<uint64_t> EventFieldValues(
    const std::vector<uint8_t>& trace,
    uint32_t field_id,
    std::vector<uint64_t>* timestamps = nullptr) {
  std::vector<uint64_t> values;
  for (auto packet :
       IdFieldView(trace, perfetto_protos_Trace_packet_field_number)) {
    for (auto event : IdFieldView(
             packet, perfetto_protos_TracePacket_track_event_field_number)) {
      if (timestamps) {
        IdFieldView ts(packet,
                       perfetto_protos_TracePacket_timestamp_field_number);
        EXPECT_EQ(ts.size(), 1u);
        if (ts.size() != 0)
          timestamps->push_back(ts.front().value.integer64);
      }
      for (auto value : IdFieldView(event, field_id))
        values.push_back(value.value.integer64);
    }
  }
  return values;
}

std::vector<std::pair<uint64_t, std::string>> InternedStrings(
    const std::vector<uint8_t>& trace,
    uint32_t table) {
  std::vector<std::pair<uint64_t, std::string>> strings;
  for (auto packet :
       IdFieldView(trace, perfetto_protos_Trace_packet_field_number)) {
    for (auto data : IdFieldView(
             packet, perfetto_protos_TracePacket_interned_data_field_number)) {
      for (auto entry : IdFieldView(data, table)) {
        IdFieldView iids(entry, 1);
        IdFieldView names(entry, 2);
        EXPECT_EQ(iids.size(), 1u);
        EXPECT_EQ(names.size(), 1u);
        if (iids.size() != 0 && names.size() != 0) {
          auto name = names.front().value.delimited;
          strings.emplace_back(
              iids.front().value.integer64,
              std::string(reinterpret_cast<const char*>(name.start), name.len));
        }
      }
    }
  }
  return strings;
}

// Shorthands for the `formats` argument of PerfettoTeHlEmitWithFormatsImpl().
constexpr uint32_t kExtras = PERFETTO_TE_EVENT_FORMAT_EXTRAS;
constexpr uint32_t kRawProto = PERFETTO_TE_EVENT_FORMAT_RAW_PROTO;
constexpr uint32_t kBothFormats = kExtras | kRawProto;

TEST_F(SharedLibTrackEventTest, TrackEventFastpathOtherDsCatDisabled) {
  TracingSession tracing_session =
      TracingSession::Builder()
          .set_data_source_name("other_nonexisting_datasource")
          .Build();
  EXPECT_FALSE(std::atomic_load(cat1.enabled));
  EXPECT_FALSE(std::atomic_load(cat2.enabled));
  EXPECT_FALSE(std::atomic_load(cat3.enabled));
}

TEST_F(SharedLibTrackEventTest, TrackEventFastpathEmptyConfigDisablesAllCats) {
  ASSERT_FALSE(std::atomic_load(cat1.enabled));
  ASSERT_FALSE(std::atomic_load(cat2.enabled));
  ASSERT_FALSE(std::atomic_load(cat3.enabled));

  TracingSession tracing_session =
      TracingSession::Builder().set_data_source_name("track_event").Build();

  EXPECT_FALSE(std::atomic_load(cat1.enabled));
  EXPECT_FALSE(std::atomic_load(cat2.enabled));
  EXPECT_FALSE(std::atomic_load(cat3.enabled));
}

TEST_F(SharedLibTrackEventTest, TrackEventFastpathOneCatEnabled) {
  ASSERT_FALSE(std::atomic_load(cat1.enabled));
  ASSERT_FALSE(std::atomic_load(cat2.enabled));
  ASSERT_FALSE(std::atomic_load(cat3.enabled));

  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("cat1")
                                       .add_disabled_category("*")
                                       .Build();

  EXPECT_TRUE(std::atomic_load(cat1.enabled));
  EXPECT_FALSE(std::atomic_load(cat2.enabled));
  EXPECT_FALSE(std::atomic_load(cat3.enabled));
}

// PerfettoTeInit() must be safe to call concurrently, including the very first
// call that registers the data source, and later calls must be no-ops.
TEST_F(SharedLibTrackEventTest, TeInitIsIdempotentAndThreadSafe) {
  constexpr int kIterations = 200;
  constexpr int kThreads = 8;
  for (int i = 0; i < kIterations; i++) {
    // Drops the registration done by SetUp() (or the previous iteration), so
    // that the threads below race on the first registration.
    perfetto::shlib::ResetForTesting();
    struct PerfettoProducerInitArgs args = PERFETTO_PRODUCER_INIT_ARGS_INIT();
    args.backends = PERFETTO_BACKEND_IN_PROCESS;
    PerfettoProducerInit(args);

    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; t++) {
      threads.emplace_back([&go] {
        while (!go.load()) {
        }
        PerfettoTeInit();
        PerfettoTeInit();
      });
    }
    go.store(true);
    for (auto& t : threads) {
      t.join();
    }
  }
  EXPECT_NE(perfetto_te_process_track_uuid, 0u);

  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("cat1")
                                       .add_disabled_category("*")
                                       .Build();
  EXPECT_TRUE(std::atomic_load(cat1.enabled));
}

// All sessions that record an event share the same timestamp because the clock
// is read once per event.
TEST_F(SharedLibTrackEventTest, TrackEventHlSessionsShareTimestamp) {
  auto first = TracingSession::Builder()
                   .set_data_source_name("track_event")
                   .add_enabled_category("cat1")
                   .set_disable_incremental_timestamps(true)
                   .Build();
  auto second = TracingSession::Builder()
                    .set_data_source_name("track_event")
                    .add_enabled_category("cat1")
                    .set_disable_incremental_timestamps(true)
                    .Build();
  // The first event resets the incremental state, and the second does not.
  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("event1"));
  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("event2"));
  first.StopBlocking();
  second.StopBlocking();
  auto collect_timestamps = [](const std::vector<uint8_t>& data,
                               std::vector<uint64_t>* timestamps) {
    for (struct PerfettoPbDecoderField packet :
         IdFieldView(data, perfetto_protos_Trace_packet_field_number)) {
      if (IdFieldView(packet,
                      perfetto_protos_TracePacket_track_event_field_number)
              .size() == 0) {
        continue;
      }
      IdFieldView timestamp(packet,
                            perfetto_protos_TracePacket_timestamp_field_number);
      ASSERT_EQ(timestamp.size(), 1u);
      timestamps->push_back(timestamp.front().value.integer64);
    }
  };
  std::vector<uint64_t> first_ts;
  std::vector<uint64_t> second_ts;
  collect_timestamps(first.ReadBlocking(), &first_ts);
  collect_timestamps(second.ReadBlocking(), &second_ts);
  ASSERT_EQ(first_ts.size(), 2u);
  ASSERT_EQ(second_ts.size(), 2u);
  EXPECT_EQ(first_ts, second_ts);
}

TEST_F(SharedLibTrackEventTest, EventFormatsFollowSessionConfig) {
  EXPECT_EQ(PerfettoTeCategoryImplGetEventFormats(nullptr), 0u);
  EXPECT_EQ(PerfettoTeCategoryImplGetEventFormats(cat1.impl), 0u);
  auto extras = TracingSession::Builder()
                    .set_data_source_name("track_event")
                    .add_enabled_category("cat1")
                    .Build();
  EXPECT_EQ(PerfettoTeCategoryImplGetEventFormats(cat1.impl), kExtras);
  EXPECT_EQ(PerfettoTeCategoryImplGetEventFormats(cat2.impl), 0u);
  auto raw_proto = TracingSession::Builder()
                       .set_data_source_name("track_event")
                       .add_enabled_category("cat1")
                       .set_raw_proto_events(true)
                       .Build();
  EXPECT_EQ(PerfettoTeCategoryImplGetEventFormats(cat1.impl), kBothFormats);
  extras.StopBlocking();
  EXPECT_EQ(PerfettoTeCategoryImplGetEventFormats(cat1.impl), kRawProto);
  raw_proto.StopBlocking();
  EXPECT_EQ(PerfettoTeCategoryImplGetEventFormats(cat1.impl), 0u);
}

TEST_F(SharedLibTrackEventTest, RawProtoMixedEventsRouteOnceAndShareTimestamp) {
  auto extras = TracingSession::Builder()
                    .set_data_source_name("track_event")
                    .add_enabled_category("cat1")
                    .set_disable_incremental_timestamps(true)
                    .Build();
  auto raw_proto = TracingSession::Builder()
                       .set_data_source_name("track_event")
                       .add_enabled_category("cat1")
                       .set_raw_proto_events(true)
                       .set_disable_incremental_timestamps(true)
                       .Build();
  PerfettoTeHlProtoFieldVarInt field{{PERFETTO_TE_HL_PROTO_TYPE_VARINT, 1000},
                                     11};
  PerfettoTeHlProtoField* proto_fields[] = {&field.header, nullptr};
  PerfettoTeHlExtraProtoFields proto{{PERFETTO_TE_HL_EXTRA_TYPE_PROTO_FIELDS},
                                     proto_fields};
  PerfettoTeHlExtra* extras_array[] = {&proto.header, nullptr};
  const uint8_t bytes[] = {0xC0, 0x3E, 22};  // field 1000 = 22.
  const char name[] = {'n', 'a', 'm', 'e'};  // Deliberately no terminator.
  ASSERT_TRUE(PerfettoTeHlEmitWithFormatsImpl(
      cat1.impl, PERFETTO_TE_TYPE_INSTANT, name, sizeof(name), kBothFormats,
      extras_array, bytes, sizeof(bytes), nullptr));
  extras.StopBlocking();
  raw_proto.StopBlocking();
  std::vector<uint64_t> extras_timestamps;
  std::vector<uint64_t> raw_proto_timestamps;
  auto extras_data = extras.ReadBlocking();
  auto raw_proto_data = raw_proto.ReadBlocking();
  EXPECT_THAT(EventFieldValues(extras_data, 1000, &extras_timestamps),
              ElementsAre(11));
  EXPECT_THAT(EventFieldValues(raw_proto_data, 1000, &raw_proto_timestamps),
              ElementsAre(22));
  ASSERT_EQ(extras_timestamps.size(), 1u);
  EXPECT_EQ(raw_proto_timestamps, extras_timestamps);
  EXPECT_THAT(InternedStrings(extras_data, 2),
              ElementsAre(std::make_pair(uint64_t{1}, std::string("name"))));
  EXPECT_TRUE(InternedStrings(raw_proto_data, 2).empty());
  EXPECT_TRUE(InternedStrings(raw_proto_data, 1).empty());
  for (auto packet :
       IdFieldView(raw_proto_data, perfetto_protos_Trace_packet_field_number)) {
    for (auto event : IdFieldView(
             packet, perfetto_protos_TracePacket_track_event_field_number)) {
      EXPECT_THAT(event,
                  AllFieldsWithId(perfetto_protos_TrackEvent_name_field_number,
                                  ElementsAre(StringField("name"))));
      EXPECT_THAT(event, AllFieldsWithId(
                             perfetto_protos_TrackEvent_categories_field_number,
                             ElementsAre(StringField("cat1"))));
    }
  }
}

TEST_F(SharedLibTrackEventTest, RawProtoSnapshotSkipsLateDifferentFormat) {
  auto extras = TracingSession::Builder()
                    .set_data_source_name("track_event")
                    .add_enabled_category("cat1")
                    .Build();
  const uint32_t formats = PerfettoTeCategoryImplGetEventFormats(cat1.impl);
  auto raw_proto = TracingSession::Builder()
                       .set_data_source_name("track_event")
                       .add_enabled_category("cat1")
                       .set_raw_proto_events(true)
                       .Build();
  auto late_extras = TracingSession::Builder()
                         .set_data_source_name("track_event")
                         .add_enabled_category("cat1")
                         .Build();
  ASSERT_TRUE(PerfettoTeHlEmitWithFormatsImpl(
      cat1.impl, PERFETTO_TE_TYPE_INSTANT, "event", 5, formats, nullptr,
      nullptr, 0, nullptr));
  late_extras.StopBlocking();
  extras.StopBlocking();
  raw_proto.StopBlocking();
  EXPECT_THAT(EventFieldValues(extras.ReadBlocking(),
                               perfetto_protos_TrackEvent_type_field_number),
              ElementsAre(perfetto_protos_TrackEvent_TYPE_INSTANT));
  EXPECT_TRUE(EventFieldValues(raw_proto.ReadBlocking(),
                               perfetto_protos_TrackEvent_type_field_number)
                  .empty());
  EXPECT_THAT(EventFieldValues(late_extras.ReadBlocking(),
                               perfetto_protos_TrackEvent_type_field_number),
              ElementsAre(perfetto_protos_TrackEvent_TYPE_INSTANT));
}

TEST_F(SharedLibTrackEventTest, CountersHaveNoNameInBothFormats) {
  auto extras = TracingSession::Builder()
                    .set_data_source_name("track_event")
                    .add_enabled_category("cat1")
                    .Build();
  auto raw_proto = TracingSession::Builder()
                       .set_data_source_name("track_event")
                       .add_enabled_category("cat1")
                       .set_raw_proto_events(true)
                       .Build();
  ASSERT_TRUE(PerfettoTeHlEmitWithFormatsImpl(
      cat1.impl, PERFETTO_TE_TYPE_INSTANT, "", 0, kBothFormats, nullptr,
      nullptr, 0, nullptr));
  ASSERT_TRUE(PerfettoTeHlEmitWithFormatsImpl(
      cat1.impl, PERFETTO_TE_TYPE_COUNTER, "c", 1, kBothFormats, nullptr,
      nullptr, 0, nullptr));
  PerfettoTeHlEmitRawProtoImpl(cat1.impl, PERFETTO_TE_TYPE_COUNTER, "c", 1,
                               nullptr, 0, nullptr);
  extras.StopBlocking();
  raw_proto.StopBlocking();
  auto extras_data = extras.ReadBlocking();
  auto raw_proto_data = raw_proto.ReadBlocking();
  EXPECT_THAT(EventFieldValues(extras_data,
                               perfetto_protos_TrackEvent_type_field_number),
              ElementsAre(perfetto_protos_TrackEvent_TYPE_INSTANT,
                          perfetto_protos_TrackEvent_TYPE_COUNTER));
  EXPECT_THAT(EventFieldValues(raw_proto_data,
                               perfetto_protos_TrackEvent_type_field_number),
              ElementsAre(perfetto_protos_TrackEvent_TYPE_INSTANT,
                          perfetto_protos_TrackEvent_TYPE_COUNTER,
                          perfetto_protos_TrackEvent_TYPE_COUNTER));
  EXPECT_THAT(InternedStrings(extras_data, 2),
              ElementsAre(std::make_pair(uint64_t{1}, std::string(""))));
  EXPECT_TRUE(InternedStrings(raw_proto_data, 2).empty());
  auto event_name_counts = [](const std::vector<uint8_t>& data) {
    std::vector<size_t> counts;
    for (auto packet :
         IdFieldView(data, perfetto_protos_Trace_packet_field_number)) {
      for (auto event : IdFieldView(
               packet, perfetto_protos_TracePacket_track_event_field_number)) {
        counts.push_back(
            IdFieldView(event, perfetto_protos_TrackEvent_name_field_number)
                .size() +
            IdFieldView(event, perfetto_protos_TrackEvent_name_iid_field_number)
                .size());
      }
    }
    return counts;
  };
  // Both formats write an empty instant name and omit counter names.
  EXPECT_THAT(event_name_counts(extras_data), ElementsAre(1u, 0u));
  EXPECT_THAT(event_name_counts(raw_proto_data), ElementsAre(1u, 0u, 0u));
}

TEST_F(SharedLibTrackEventTest, RawProtoNamedTrackAndInlineName) {
  auto session = TracingSession::Builder()
                     .set_data_source_name("track_event")
                     .add_enabled_category("cat1")
                     .set_raw_proto_events(true)
                     .Build();
  PerfettoTeHlExtraNamedTrack track{{PERFETTO_TE_HL_EXTRA_TYPE_NAMED_TRACK},
                                    "named",
                                    7,
                                    PerfettoTeProcessTrackUuid(),
                                    true};
  const char name[] = {'x', 'y'};
  ASSERT_TRUE(PerfettoTeHlEmitWithFormatsImpl(
      cat1.impl, PERFETTO_TE_TYPE_INSTANT, name, sizeof(name), kRawProto,
      nullptr, nullptr, 0, &track.header));
  session.StopBlocking();
  auto data = session.ReadBlocking();
  EXPECT_THAT(EventFieldValues(
                  data, perfetto_protos_TrackEvent_track_uuid_field_number),
              ElementsAre(PerfettoTeNamedTrackUuid(
                  "named", 7, PerfettoTeProcessTrackUuid())));
  EXPECT_TRUE(InternedStrings(data, 2).empty());
  for (auto packet :
       IdFieldView(data, perfetto_protos_Trace_packet_field_number)) {
    for (auto event : IdFieldView(
             packet, perfetto_protos_TracePacket_track_event_field_number)) {
      EXPECT_THAT(event,
                  AllFieldsWithId(perfetto_protos_TrackEvent_name_field_number,
                                  ElementsAre(StringField("xy"))));
    }
  }
}

TEST_F(SharedLibTrackEventTest,
       InvalidRawProtoInputDoesNotTouchExtrasSequence) {
  auto extras = TracingSession::Builder()
                    .set_data_source_name("track_event")
                    .add_enabled_category("cat1")
                    .Build();
  auto raw_proto = TracingSession::Builder()
                       .set_data_source_name("track_event")
                       .add_enabled_category("cat1")
                       .set_raw_proto_events(true)
                       .Build();
  // A NULL category or perfetto_te_any_categories (NULL descriptor).
  EXPECT_FALSE(PerfettoTeHlEmitWithFormatsImpl(
      nullptr, PERFETTO_TE_TYPE_INSTANT, "bad", 3, kBothFormats, nullptr,
      nullptr, 0, nullptr));
  EXPECT_FALSE(PerfettoTeHlEmitWithFormatsImpl(
      perfetto_te_any_categories, PERFETTO_TE_TYPE_INSTANT, "bad", 3,
      kBothFormats, nullptr, nullptr, 0, nullptr));
  EXPECT_FALSE(PerfettoTeHlEmitWithFormatsImpl(
      perfetto_te_any_categories, PERFETTO_TE_TYPE_INSTANT, "bad", 3, kExtras,
      nullptr, nullptr, 0, nullptr));
  PerfettoTeHlEmitRawProtoImpl(nullptr, PERFETTO_TE_TYPE_INSTANT, "bad", 3,
                               nullptr, 0, nullptr);
  PerfettoTeHlEmitRawProtoImpl(perfetto_te_any_categories,
                               PERFETTO_TE_TYPE_INSTANT, "bad", 3, nullptr, 0,
                               nullptr);
  // Truncated fields.
  const uint8_t truncated[] = {0x12, 99};
  EXPECT_FALSE(PerfettoTeHlEmitWithFormatsImpl(
      cat1.impl, PERFETTO_TE_TYPE_INSTANT, "bad", 3, kBothFormats, nullptr,
      truncated, sizeof(truncated), nullptr));
  // Too large.
  EXPECT_FALSE(PerfettoTeHlEmitWithFormatsImpl(
      cat1.impl, PERFETTO_TE_TYPE_INSTANT, "bad",
      PERFETTO_TE_HL_MAX_RAW_PROTO_EVENT_SIZE + 1, kBothFormats, nullptr,
      nullptr, 0, nullptr));
  // A size without a name.
  EXPECT_FALSE(PerfettoTeHlEmitWithFormatsImpl(
      cat1.impl, PERFETTO_TE_TYPE_INSTANT, nullptr, 1, kBothFormats, nullptr,
      nullptr, 0, nullptr));
  // An unknown format bit.
  EXPECT_FALSE(PerfettoTeHlEmitWithFormatsImpl(
      cat1.impl, PERFETTO_TE_TYPE_INSTANT, "bad", 3, 4, nullptr, nullptr, 0,
      nullptr));
  // A RAW_PROTO track that is not a track extra.
  PerfettoTeHlExtra invalid_track{PERFETTO_TE_HL_EXTRA_TYPE_COUNTER_INT64};
  EXPECT_FALSE(PerfettoTeHlEmitWithFormatsImpl(
      cat1.impl, PERFETTO_TE_TYPE_INSTANT, "bad", 3, kBothFormats, nullptr,
      nullptr, 0, &invalid_track));
  ASSERT_TRUE(PerfettoTeHlEmitWithFormatsImpl(
      cat1.impl, PERFETTO_TE_TYPE_INSTANT, "good", 4, kBothFormats, nullptr,
      nullptr, 0, nullptr));
  extras.StopBlocking();
  raw_proto.StopBlocking();
  auto extras_data = extras.ReadBlocking();
  auto raw_proto_data = raw_proto.ReadBlocking();
  for (const auto& data : {extras_data, raw_proto_data}) {
    EXPECT_THAT(
        EventFieldValues(data, perfetto_protos_TrackEvent_type_field_number),
        ElementsAre(perfetto_protos_TrackEvent_TYPE_INSTANT));
  }
  EXPECT_THAT(InternedStrings(extras_data, 2),
              ElementsAre(std::make_pair(uint64_t{1}, std::string("good"))));
  EXPECT_TRUE(InternedStrings(raw_proto_data, 2).empty());
}

TEST_F(SharedLibTrackEventTest, TrackEventCategoryCallback) {
  StrictMock<MockFunction<void(struct PerfettoTeCategoryImpl*,
                               PerfettoDsInstanceIndex, bool, bool)>>
      mf;

  auto f = [](struct PerfettoTeCategoryImpl* cat, PerfettoDsInstanceIndex i,
              bool created, bool global_state_changed, void* mf) {
    static_cast<MockFunction<void(struct PerfettoTeCategoryImpl*,
                                  PerfettoDsInstanceIndex, bool, bool)>*>(mf)
        ->Call(cat, i, created, global_state_changed);
  };

  PerfettoTeCategorySetCallback(&cat1, f, &mf);
  PerfettoTeCategorySetCallback(&cat2, f, &mf);
  PerfettoTeCategorySetCallback(&cat3, f, &mf);

  EXPECT_CALL(
      mf, Call(cat1.impl, _, /*created=*/true, /*global_state_changed=*/true))
      .WillOnce(Return());
  EXPECT_CALL(
      mf, Call(cat2.impl, _, /*created=*/true, /*global_state_changed=*/true))
      .WillOnce(Return());
  EXPECT_CALL(mf, Call(cat3.impl, _, /*created=*/_, /*global_state_changed=*/_))
      .Times(0);

  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("cat1")
                                       .add_enabled_category("cat2")
                                       .add_disabled_category("*")
                                       .Build();

  testing::Mock::VerifyAndClear(&mf);

  EXPECT_CALL(
      mf, Call(cat1.impl, _, /*created=*/true, /*global_state_changed=*/false))
      .WillOnce(Return());
  EXPECT_CALL(mf, Call(cat2.impl, _, /*created=*/_, /*global_state_changed=*/_))
      .Times(0);
  EXPECT_CALL(mf, Call(cat3.impl, _, /*created=*/_, /*global_state_changed=*/_))
      .Times(0);

  TracingSession tracing_session2 = TracingSession::Builder()
                                        .set_data_source_name("track_event")
                                        .add_enabled_category("cat1")
                                        .add_disabled_category("*")
                                        .Build();

  testing::Mock::VerifyAndClear(&mf);

  EXPECT_CALL(
      mf, Call(cat1.impl, _, /*created=*/false, /*global_state_changed=*/false))
      .WillOnce(Return());
  EXPECT_CALL(mf, Call(cat2.impl, _, /*created=*/_, /*global_state_changed=*/_))
      .Times(0);
  EXPECT_CALL(mf, Call(cat3.impl, _, /*created=*/_, /*global_state_changed=*/_))
      .Times(0);

  tracing_session2.StopBlocking();

  testing::Mock::VerifyAndClear(&mf);

  EXPECT_CALL(
      mf, Call(cat1.impl, _, /*created=*/false, /*global_state_changed=*/true))
      .WillOnce(Return());
  EXPECT_CALL(
      mf, Call(cat2.impl, _, /*created=*/false, /*global_state_changed=*/true))
      .WillOnce(Return());
  EXPECT_CALL(mf, Call(cat3.impl, _, /*created=*/_, /*global_state_changed=*/_))
      .Times(0);

  tracing_session.StopBlocking();

  testing::Mock::VerifyAndClear(&mf);
}

TEST_F(SharedLibTrackEventTest, TrackEventHlCategory) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  EXPECT_TRUE(std::atomic_load(cat1.enabled));
  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT(""));

  // After a clear, the next event must emit the category definition again.
  perfetto::test::TracingMuxerImplInternalsForTest::ClearIncrementalState();
  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT(""));

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  size_t num_events = 0;
  for (struct PerfettoPbDecoderField trace_field : FieldView(data)) {
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    if (track_event.size() == 0) {
      continue;
    }
    ++num_events;
    IdFieldView cat_iid_fields(
        track_event.front(),
        perfetto_protos_TrackEvent_category_iids_field_number);
    ASSERT_THAT(cat_iid_fields, ElementsAre(VarIntField(_)));
    uint64_t cat_iid = cat_iid_fields.front().value.integer64;
    EXPECT_THAT(
        trace_field,
        AllFieldsWithId(
            perfetto_protos_TracePacket_interned_data_field_number,
            ElementsAre(AllFieldsWithId(
                perfetto_protos_InternedData_event_categories_field_number,
                ElementsAre(MsgField(UnorderedElementsAre(
                    PbField(perfetto_protos_EventCategory_iid_field_number,
                            VarIntField(cat_iid)),
                    PbField(perfetto_protos_EventCategory_name_field_number,
                            StringField("cat1")))))))));
  }
  EXPECT_EQ(num_events, 2u);
}

TEST_F(SharedLibTrackEventTest, TrackEventHlDynamicCategory) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("dyn1")
                                       .add_enabled_category("cat1")
                                       .add_disabled_category("*")
                                       .Build();

  PERFETTO_TE(PERFETTO_TE_DYNAMIC_CATEGORY, PERFETTO_TE_INSTANT(""),
              PERFETTO_TE_DYNAMIC_CATEGORY_STRING("dyn2"));
  PERFETTO_TE(PERFETTO_TE_DYNAMIC_CATEGORY, PERFETTO_TE_INSTANT(""),
              PERFETTO_TE_DYNAMIC_CATEGORY_STRING("dyn1"));

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  bool found = false;
  for (struct PerfettoPbDecoderField trace_field : FieldView(data)) {
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    if (track_event.size() == 0) {
      continue;
    }
    found = true;
    EXPECT_THAT(track_event,
                ElementsAre(AllFieldsWithId(
                    perfetto_protos_TrackEvent_categories_field_number,
                    ElementsAre(StringField("dyn1")))));
  }
  EXPECT_TRUE(found);
}

TEST_F(SharedLibTrackEventTest, TrackEventHlDynamicCategoryTags) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_tag("tag1")
                                       .add_disabled_category("*")
                                       .Build();

  // Only the tagged category is enabled, so a cache keyed by name alone
  // would incorrectly enable the untagged event too.
  const char* tags[] = {"tag1"};
  struct PerfettoTeCategoryDescriptor with_tag = {"dyn", nullptr, tags, 1};
  struct PerfettoTeHlExtraDynamicCategory with_tag_extra = {
      {PERFETTO_TE_HL_EXTRA_TYPE_DYNAMIC_CATEGORY}, &with_tag};
  PERFETTO_TE(PERFETTO_TE_DYNAMIC_CATEGORY, PERFETTO_TE_INSTANT("tagged"),
              &with_tag_extra.header);
  PERFETTO_TE(PERFETTO_TE_DYNAMIC_CATEGORY, PERFETTO_TE_INSTANT("untagged"),
              PERFETTO_TE_DYNAMIC_CATEGORY_STRING("dyn"));

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  size_t num_events = 0;
  for (struct PerfettoPbDecoderField trace_field : FieldView(data)) {
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    num_events += track_event.size();
  }
  EXPECT_EQ(num_events, 1u);
}

TEST_F(SharedLibTrackEventTest, TrackEventHlDynamicCategoryMultipleSessions) {
  TracingSession tracing_session1 = TracingSession::Builder()
                                        .set_data_source_name("track_event")
                                        .add_enabled_category("cat1")
                                        .add_enabled_category("dyn1")
                                        .add_disabled_category("dyn2")
                                        .add_disabled_category("*")
                                        .Build();

  TracingSession tracing_session2 = TracingSession::Builder()
                                        .set_data_source_name("track_event")
                                        .add_enabled_category("cat1")
                                        .add_enabled_category("dyn2")
                                        .add_disabled_category("dyn1")
                                        .add_disabled_category("*")
                                        .Build();

  PERFETTO_TE(PERFETTO_TE_DYNAMIC_CATEGORY,
              PERFETTO_TE_INSTANT("interned_string"),
              PERFETTO_TE_DYNAMIC_CATEGORY_STRING("dyn1"));
  PERFETTO_TE(PERFETTO_TE_DYNAMIC_CATEGORY,
              PERFETTO_TE_INSTANT("interned_string"),
              PERFETTO_TE_DYNAMIC_CATEGORY_STRING("dyn2"));
  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT(""));

  tracing_session1.StopBlocking();
  std::vector<uint8_t> data1 = tracing_session1.ReadBlocking();
  EXPECT_THAT(
      FieldView(data1),
      Contains(PbField(
          perfetto_protos_Trace_packet_field_number,
          MsgField(AllOf(
              Contains(PbField(
                  perfetto_protos_TracePacket_track_event_field_number,
                  MsgField(Contains(PbField(
                      perfetto_protos_TrackEvent_categories_field_number,
                      StringField("dyn1")))))),
              Contains(PbField(
                  perfetto_protos_TracePacket_interned_data_field_number,
                  MsgField(Contains(PbField(
                      perfetto_protos_InternedData_event_names_field_number,
                      MsgField(Contains(
                          PbField(perfetto_protos_EventName_name_field_number,
                                  StringField("interned_string"))))))))))))));
  tracing_session2.StopBlocking();
  std::vector<uint8_t> data2 = tracing_session2.ReadBlocking();
  EXPECT_THAT(
      FieldView(data2),
      Contains(PbField(
          perfetto_protos_Trace_packet_field_number,
          MsgField(AllOf(
              Contains(PbField(
                  perfetto_protos_TracePacket_track_event_field_number,
                  MsgField(Contains(PbField(
                      perfetto_protos_TrackEvent_categories_field_number,
                      StringField("dyn2")))))),
              Contains(PbField(
                  perfetto_protos_TracePacket_interned_data_field_number,
                  MsgField(Contains(PbField(
                      perfetto_protos_InternedData_event_names_field_number,
                      MsgField(Contains(
                          PbField(perfetto_protos_EventName_name_field_number,
                                  StringField("interned_string"))))))))))))));
}

// Runs each test on a v1 writer and on a tracing v2 writer.
// The parameter is the packet encoding that the writer gives.
class SharedLibTrackEventEncodingTest
    : public SharedLibTrackEventTest,
      public testing::WithParamInterface<uint32_t> {
 protected:
  TracingSession StartSession(bool raw_proto = false) {
    auto builder = TracingSession::Builder()
                       .set_data_source_name("track_event")
                       .set_raw_proto_events(raw_proto)
                       .add_enabled_category("*");
    if (GetParam() == PERFETTO_PB_MSG_ENCODING_PROTO_GROUP)
      builder.set_v2_probability(100);
    return builder.Build();
  }
};

TEST_P(SharedLibTrackEventEncodingTest, RawProtoPathMatchesWithFormats) {
  auto raw_proto = StartSession(/*raw_proto=*/true);
  auto extras = StartSession(/*raw_proto=*/false);
  const uint8_t bytes[] = {0xC0, 0x3E, 22};       // field 1000 = 22.
  const char name[] = {'e', 'v', 'e', 'n', 't'};  // Deliberately no NUL.
  ASSERT_TRUE(PerfettoTeHlEmitWithFormatsImpl(
      cat1.impl, PERFETTO_TE_TYPE_INSTANT, name, sizeof(name), kRawProto,
      nullptr, bytes, sizeof(bytes), nullptr));
  PerfettoTeHlEmitRawProtoImpl(cat1.impl, PERFETTO_TE_TYPE_INSTANT, name,
                               sizeof(name), bytes, sizeof(bytes), nullptr);
  // Counter on a named track. Counters carry no name.
  PerfettoTeHlExtraNamedTrack track{
      {PERFETTO_TE_HL_EXTRA_TYPE_NAMED_TRACK}, "counter", 0, 0, true};
  const uint8_t counter[] = {0xF0, 0x01, 7};  // counter_value (30) = 7.
  PerfettoTeHlEmitRawProtoImpl(cat1.impl, PERFETTO_TE_TYPE_COUNTER, "", 0,
                               counter, sizeof(counter), &track.header);
  raw_proto.StopBlocking();
  extras.StopBlocking();
  auto data = raw_proto.ReadBlocking();
  EXPECT_THAT(
      EventFieldValues(data, perfetto_protos_TrackEvent_type_field_number),
      ElementsAre(perfetto_protos_TrackEvent_TYPE_INSTANT,
                  perfetto_protos_TrackEvent_TYPE_INSTANT,
                  perfetto_protos_TrackEvent_TYPE_COUNTER));
  EXPECT_THAT(EventFieldValues(data, 1000), ElementsAre(22, 22));
  EXPECT_THAT(EventFieldValues(data, 30), ElementsAre(7));
  EXPECT_TRUE(InternedStrings(data, 1).empty());
  EXPECT_TRUE(InternedStrings(data, 2).empty());
  size_t named_events = 0;
  for (auto packet :
       IdFieldView(data, perfetto_protos_Trace_packet_field_number)) {
    for (auto event : IdFieldView(
             packet, perfetto_protos_TracePacket_track_event_field_number)) {
      IdFieldView event_name(event,
                             perfetto_protos_TrackEvent_name_field_number);
      if (event_name.size() == 0)
        continue;
      ++named_events;
      EXPECT_THAT(event_name.front(), StringField("event"));
    }
  }
  EXPECT_EQ(named_events, 2u);
  EXPECT_TRUE(EventFieldValues(extras.ReadBlocking(),
                               perfetto_protos_TrackEvent_type_field_number)
                  .empty());
}

TEST_P(SharedLibTrackEventEncodingTest, TrackEventHlInstant) {
  auto tracing_session = StartSession();

  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("event"));

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  bool found = false;
  for (struct PerfettoPbDecoderField trace_field : FieldView(data)) {
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    if (track_event.size() == 0) {
      continue;
    }
    found = true;
    ASSERT_THAT(track_event,
                ElementsAre(AllFieldsWithId(
                    perfetto_protos_TrackEvent_type_field_number,
                    ElementsAre(VarIntField(
                        perfetto_protos_TrackEvent_TYPE_INSTANT)))));
    IdFieldView name_iid_fields(
        track_event.front(), perfetto_protos_TrackEvent_name_iid_field_number);
    ASSERT_THAT(name_iid_fields, ElementsAre(VarIntField(_)));
    uint64_t name_iid = name_iid_fields.front().value.integer64;
    EXPECT_THAT(trace_field,
                AllFieldsWithId(
                    perfetto_protos_TracePacket_interned_data_field_number,
                    ElementsAre(AllFieldsWithId(
                        perfetto_protos_InternedData_event_names_field_number,
                        ElementsAre(MsgField(UnorderedElementsAre(
                            PbField(perfetto_protos_EventName_iid_field_number,
                                    VarIntField(name_iid)),
                            PbField(perfetto_protos_EventName_name_field_number,
                                    StringField("event")))))))));
  }
  EXPECT_TRUE(found);
}

TEST_P(SharedLibTrackEventEncodingTest, TrackEventLlInstant) {
  auto tracing_session = StartSession();

  if (PERFETTO_UNLIKELY(PERFETTO_ATOMIC_LOAD_EXPLICIT(
          cat1.enabled, PERFETTO_MEMORY_ORDER_RELAXED))) {
    struct PerfettoTeTimestamp timestamp = PerfettoTeGetTimestamp();
    int32_t type = PERFETTO_TE_TYPE_INSTANT;
    const char* name = "event";
    for (struct PerfettoTeLlIterator ctx =
             PerfettoTeLlBeginSlowPath(&cat1, timestamp);
         ctx.impl.ds.tracer != nullptr;
         PerfettoTeLlNext(&cat1, timestamp, &ctx)) {
      uint64_t name_iid;
      {
        struct PerfettoDsRootTracePacket trace_packet;
        PerfettoTeLlPacketBegin(&ctx, &trace_packet);
        EXPECT_EQ(trace_packet.msg.msg.encoding, GetParam());
        PerfettoTeLlWriteTimestamp(&trace_packet.msg, &timestamp);
        perfetto_protos_TracePacket_set_sequence_flags(
            &trace_packet.msg,
            perfetto_protos_TracePacket_SEQ_NEEDS_INCREMENTAL_STATE);
        {
          struct PerfettoTeLlInternContext intern_ctx;
          PerfettoTeLlInternContextInit(&intern_ctx, ctx.impl.incr,
                                        &trace_packet.msg);
          PerfettoTeLlInternRegisteredCat(&intern_ctx, &cat1);
          name_iid = PerfettoTeLlInternEventName(&intern_ctx, name);
          PerfettoTeLlInternContextDestroy(&intern_ctx);
        }
        {
          struct perfetto_protos_TrackEvent te_msg;
          perfetto_protos_TracePacket_begin_track_event(&trace_packet.msg,
                                                        &te_msg);
          perfetto_protos_TrackEvent_set_type(
              &te_msg, static_cast<enum perfetto_protos_TrackEvent_Type>(type));
          PerfettoTeLlWriteRegisteredCat(&te_msg, &cat1);
          PerfettoTeLlWriteInternedEventName(&te_msg, name_iid);
          perfetto_protos_TracePacket_end_track_event(&trace_packet.msg,
                                                      &te_msg);
        }
        PerfettoTeLlPacketEnd(&ctx, &trace_packet);
      }
    }
  }

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  bool found = false;
  for (struct PerfettoPbDecoderField trace_field : FieldView(data)) {
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    if (track_event.size() == 0) {
      continue;
    }
    found = true;
    ASSERT_THAT(track_event,
                ElementsAre(AllFieldsWithId(
                    perfetto_protos_TrackEvent_type_field_number,
                    ElementsAre(VarIntField(
                        perfetto_protos_TrackEvent_TYPE_INSTANT)))));
    IdFieldView name_iid_fields(
        track_event.front(), perfetto_protos_TrackEvent_name_iid_field_number);
    ASSERT_THAT(name_iid_fields, ElementsAre(VarIntField(_)));
    uint64_t name_iid = name_iid_fields.front().value.integer64;
    EXPECT_THAT(trace_field,
                AllFieldsWithId(
                    perfetto_protos_TracePacket_interned_data_field_number,
                    ElementsAre(AllFieldsWithId(
                        perfetto_protos_InternedData_event_names_field_number,
                        ElementsAre(MsgField(UnorderedElementsAre(
                            PbField(perfetto_protos_EventName_iid_field_number,
                                    VarIntField(name_iid)),
                            PbField(perfetto_protos_EventName_name_field_number,
                                    StringField("event")))))))));
  }
  EXPECT_TRUE(found);
}

TEST_F(SharedLibTrackEventTest, TrackEventLlInternDbgArgName) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  uint64_t dbg_arg_iid = 0;
  if (PERFETTO_UNLIKELY(PERFETTO_ATOMIC_LOAD_EXPLICIT(
          cat1.enabled, PERFETTO_MEMORY_ORDER_RELAXED))) {
    struct PerfettoTeTimestamp timestamp = PerfettoTeGetTimestamp();
    for (struct PerfettoTeLlIterator ctx =
             PerfettoTeLlBeginSlowPath(&cat1, timestamp);
         ctx.impl.ds.tracer != nullptr;
         PerfettoTeLlNext(&cat1, timestamp, &ctx)) {
      uint64_t name_iid = 0;
      struct PerfettoDsRootTracePacket trace_packet;
      PerfettoTeLlPacketBegin(&ctx, &trace_packet);
      PerfettoTeLlWriteTimestamp(&trace_packet.msg, &timestamp);
      perfetto_protos_TracePacket_set_sequence_flags(
          &trace_packet.msg,
          perfetto_protos_TracePacket_SEQ_NEEDS_INCREMENTAL_STATE);
      {
        struct PerfettoTeLlInternContext intern_ctx;
        PerfettoTeLlInternContextInit(&intern_ctx, ctx.impl.incr,
                                      &trace_packet.msg);
        PerfettoTeLlInternRegisteredCat(&intern_ctx, &cat1);
        name_iid = PerfettoTeLlInternEventName(&intern_ctx, "event");
        dbg_arg_iid = PerfettoTeLlInternDbgArgName(&intern_ctx, "my_arg");
        PerfettoTeLlInternContextDestroy(&intern_ctx);
      }
      {
        struct perfetto_protos_TrackEvent te_msg;
        perfetto_protos_TracePacket_begin_track_event(&trace_packet.msg,
                                                      &te_msg);
        perfetto_protos_TrackEvent_set_type(
            &te_msg, perfetto_protos_TrackEvent_TYPE_INSTANT);
        PerfettoTeLlWriteRegisteredCat(&te_msg, &cat1);
        PerfettoTeLlWriteInternedEventName(&te_msg, name_iid);
        {
          struct perfetto_protos_DebugAnnotation dbg_arg;
          perfetto_protos_TrackEvent_begin_debug_annotations(&te_msg, &dbg_arg);
          perfetto_protos_DebugAnnotation_set_name_iid(&dbg_arg, dbg_arg_iid);
          perfetto_protos_DebugAnnotation_set_uint_value(&dbg_arg, 42);
          perfetto_protos_TrackEvent_end_debug_annotations(&te_msg, &dbg_arg);
        }
        perfetto_protos_TracePacket_end_track_event(&trace_packet.msg, &te_msg);
      }
      PerfettoTeLlPacketEnd(&ctx, &trace_packet);
    }
  }

  ASSERT_NE(dbg_arg_iid, 0u);

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  bool found = false;
  for (struct PerfettoPbDecoderField trace_field : FieldView(data)) {
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    if (track_event.size() == 0) {
      continue;
    }
    found = true;
    EXPECT_THAT(
        trace_field,
        AllFieldsWithId(
            perfetto_protos_TracePacket_interned_data_field_number,
            ElementsAre(AllOf(
                AllFieldsWithId(
                    perfetto_protos_InternedData_debug_annotation_names_field_number,
                    ElementsAre(MsgField(UnorderedElementsAre(
                        PbField(
                            perfetto_protos_DebugAnnotationName_iid_field_number,
                            VarIntField(dbg_arg_iid)),
                        PbField(
                            perfetto_protos_DebugAnnotationName_name_field_number,
                            StringField("my_arg")))))),
                AllFieldsWithId(
                    perfetto_protos_InternedData_event_names_field_number,
                    ElementsAre(MsgField(UnorderedElementsAre(
                        PbField(perfetto_protos_EventName_iid_field_number,
                                VarIntField(_)),
                        PbField(perfetto_protos_EventName_name_field_number,
                                StringField("event"))))))))));
  }
  EXPECT_TRUE(found);
}

INSTANTIATE_TEST_SUITE_P(
    Encoding,
    SharedLibTrackEventEncodingTest,
    testing::Values(PERFETTO_PB_MSG_ENCODING_LENGTH_DELIMITED,
                    PERFETTO_PB_MSG_ENCODING_PROTO_GROUP),
    [](const testing::TestParamInfo<uint32_t>& info) {
      return info.param == PERFETTO_PB_MSG_ENCODING_PROTO_GROUP ? "V2" : "V1";
    });

TEST_F(SharedLibTrackEventTest, TrackEventHlInstantNoIntern) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("event"), PERFETTO_TE_NO_INTERN());

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  bool found = false;
  for (struct PerfettoPbDecoderField trace_field : FieldView(data)) {
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    if (track_event.size() == 0) {
      continue;
    }
    found = true;
    ASSERT_THAT(
        track_event,
        ElementsAre(AllOf(
            AllFieldsWithId(perfetto_protos_TrackEvent_type_field_number,
                            ElementsAre(VarIntField(
                                perfetto_protos_TrackEvent_TYPE_INSTANT))),
            AllFieldsWithId(perfetto_protos_TrackEvent_name_field_number,
                            ElementsAre(StringField("event"))))));
  }
  EXPECT_TRUE(found);
}

TEST_F(SharedLibTrackEventTest, TrackEventHlDbgArg) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("event"),
              PERFETTO_TE_ARG_UINT64("arg_name", 42));

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  bool found = false;
  for (struct PerfettoPbDecoderField trace_field : FieldView(data)) {
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    if (track_event.size() == 0) {
      continue;
    }
    found = true;
    ASSERT_THAT(track_event,
                ElementsAre(AllFieldsWithId(
                    perfetto_protos_TrackEvent_type_field_number,
                    ElementsAre(VarIntField(
                        perfetto_protos_TrackEvent_TYPE_INSTANT)))));
    IdFieldView name_iid_fields(
        track_event.front(), perfetto_protos_TrackEvent_name_iid_field_number);
    ASSERT_THAT(name_iid_fields, ElementsAre(VarIntField(_)));
    uint64_t name_iid = name_iid_fields.front().value.integer64;
    IdFieldView debug_annot_fields(
        track_event.front(),
        perfetto_protos_TrackEvent_debug_annotations_field_number);
    ASSERT_THAT(
        debug_annot_fields,
        ElementsAre(MsgField(UnorderedElementsAre(
            PbField(perfetto_protos_DebugAnnotation_name_iid_field_number,
                    VarIntField(_)),
            PbField(perfetto_protos_DebugAnnotation_uint_value_field_number,
                    VarIntField(42))))));
    uint64_t arg_name_iid =
        IdFieldView(debug_annot_fields.front(),
                    perfetto_protos_DebugAnnotation_name_iid_field_number)
            .front()
            .value.integer64;
    EXPECT_THAT(
        trace_field,
        AllFieldsWithId(
            perfetto_protos_TracePacket_interned_data_field_number,
            ElementsAre(AllOf(
                AllFieldsWithId(
                    perfetto_protos_InternedData_event_names_field_number,
                    ElementsAre(MsgField(UnorderedElementsAre(
                        PbField(perfetto_protos_EventName_iid_field_number,
                                VarIntField(name_iid)),
                        PbField(perfetto_protos_EventName_name_field_number,
                                StringField("event")))))),
                AllFieldsWithId(
                    perfetto_protos_InternedData_debug_annotation_names_field_number,
                    ElementsAre(MsgField(UnorderedElementsAre(
                        PbField(
                            perfetto_protos_DebugAnnotationName_iid_field_number,
                            VarIntField(arg_name_iid)),
                        PbField(
                            perfetto_protos_DebugAnnotationName_name_field_number,
                            StringField("arg_name"))))))))));
  }
  EXPECT_TRUE(found);
}

TEST_F(SharedLibTrackEventTest, TrackEventHlNamedTrack) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("event"),
              PERFETTO_TE_NAMED_TRACK("MyTrack", 1, 2));

  uint64_t kExpectedUuid = PerfettoTeNamedTrackUuid("MyTrack", 1, 2);

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  EXPECT_THAT(
      FieldView(data),
      AllOf(
          Contains(PbField(
              perfetto_protos_Trace_packet_field_number,
              AllFieldsWithId(
                  perfetto_protos_TracePacket_track_descriptor_field_number,
                  ElementsAre(MsgField(UnorderedElementsAre(
                      PbField(perfetto_protos_TrackDescriptor_uuid_field_number,
                              VarIntField(kExpectedUuid)),
                      PbField(perfetto_protos_TrackDescriptor_name_field_number,
                              StringField("MyTrack")),
                      PbField(
                          perfetto_protos_TrackDescriptor_parent_uuid_field_number,
                          VarIntField(2)))))))),
          Contains(PbField(
              perfetto_protos_Trace_packet_field_number,
              AllFieldsWithId(
                  perfetto_protos_TracePacket_track_event_field_number,
                  ElementsAre(AllOf(
                      AllFieldsWithId(
                          perfetto_protos_TrackEvent_type_field_number,
                          ElementsAre(VarIntField(
                              perfetto_protos_TrackEvent_TYPE_INSTANT))),
                      AllFieldsWithId(
                          perfetto_protos_TrackEvent_track_uuid_field_number,
                          ElementsAre(VarIntField(kExpectedUuid))))))))));
}

TEST_F(SharedLibTrackEventTest, TrackEventHlRegisteredCounter) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  PerfettoTeRegisteredTrack my_counter_track;
  PerfettoTeCounterTrackParams counter_params =
      PerfettoTeCounterTrackParamsDefault();
  counter_params.track.is_name_static = true;
  PerfettoTeCounterTrackRegister(&my_counter_track, "MyCounter",
                                 PerfettoTeProcessTrackUuid(), counter_params);

  PERFETTO_TE(cat1, PERFETTO_TE_COUNTER(),
              PERFETTO_TE_REGISTERED_TRACK(&my_counter_track),
              PERFETTO_TE_INT_COUNTER(42));

  PerfettoTeRegisteredTrackUnregister(&my_counter_track);

  uint64_t kExpectedUuid =
      PerfettoTeCounterTrackUuid("MyCounter", PerfettoTeProcessTrackUuid());

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  EXPECT_THAT(
      FieldView(data),
      AllOf(
          Contains(PbField(
              perfetto_protos_Trace_packet_field_number,
              AllFieldsWithId(
                  perfetto_protos_TracePacket_track_descriptor_field_number,
                  ElementsAre(MsgField(UnorderedElementsAre(
                      PbField(perfetto_protos_TrackDescriptor_uuid_field_number,
                              VarIntField(kExpectedUuid)),
                      PbField(
                          perfetto_protos_TrackDescriptor_static_name_field_number,
                          StringField("MyCounter")),
                      PbField(
                          perfetto_protos_TrackDescriptor_parent_uuid_field_number,
                          VarIntField(PerfettoTeProcessTrackUuid())),
                      PbField(
                          perfetto_protos_TrackDescriptor_counter_field_number,
                          MsgField(_)))))))),
          Contains(PbField(
              perfetto_protos_Trace_packet_field_number,
              AllFieldsWithId(
                  perfetto_protos_TracePacket_track_event_field_number,
                  ElementsAre(AllOf(
                      AllFieldsWithId(
                          perfetto_protos_TrackEvent_type_field_number,
                          ElementsAre(VarIntField(
                              perfetto_protos_TrackEvent_TYPE_COUNTER))),
                      AllFieldsWithId(
                          perfetto_protos_TrackEvent_counter_value_field_number,
                          ElementsAre(VarIntField(42))),
                      AllFieldsWithId(
                          perfetto_protos_TrackEvent_track_uuid_field_number,
                          ElementsAre(VarIntField(kExpectedUuid))))))))));
}

TEST_F(SharedLibTrackEventTest, TrackEventHlCounterValueOnlyOnCounters) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("event"), PERFETTO_TE_INT_COUNTER(42),
              PERFETTO_TE_DOUBLE_COUNTER(4.5));

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  EXPECT_THAT(
      FieldView(data),
      Contains(PbField(
          perfetto_protos_Trace_packet_field_number,
          AllFieldsWithId(
              perfetto_protos_TracePacket_track_event_field_number,
              ElementsAre(AllOf(
                  AllFieldsWithId(
                      perfetto_protos_TrackEvent_type_field_number,
                      ElementsAre(VarIntField(
                          perfetto_protos_TrackEvent_TYPE_INSTANT))),
                  AllFieldsWithId(
                      perfetto_protos_TrackEvent_counter_value_field_number,
                      ElementsAre()),
                  AllFieldsWithId(
                      perfetto_protos_TrackEvent_double_counter_value_field_number,
                      ElementsAre())))))));
}

TEST_F(SharedLibTrackEventTest, TrackEventHlNestedTrackThread) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("event"),
              PERFETTO_TE_NESTED_TRACKS(PERFETTO_TE_NESTED_TRACK_THREAD()));

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  // The event and the thread descriptor must use the same uuid.
  const uint64_t kThreadTrackUuid = PerfettoTeThreadTrackUuid();
  EXPECT_THAT(
      FieldView(data),
      AllOf(Contains(PbField(
                perfetto_protos_Trace_packet_field_number,
                AllFieldsWithId(
                    perfetto_protos_TracePacket_track_descriptor_field_number,
                    ElementsAre(AllOf(
                        AllFieldsWithId(
                            perfetto_protos_TrackDescriptor_uuid_field_number,
                            ElementsAre(VarIntField(kThreadTrackUuid))),
                        AllFieldsWithId(
                            perfetto_protos_TrackDescriptor_thread_field_number,
                            ElementsAre(MsgField(_)))))))),
            Contains(PbField(
                perfetto_protos_Trace_packet_field_number,
                AllFieldsWithId(
                    perfetto_protos_TracePacket_track_event_field_number,
                    ElementsAre(AllFieldsWithId(
                        perfetto_protos_TrackEvent_track_uuid_field_number,
                        ElementsAre(VarIntField(kThreadTrackUuid)))))))));
}

TEST_F(SharedLibTrackEventTest, TrackEventHlRegisteredState) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  PerfettoTeRegisteredTrack my_state_track;
  PerfettoTeStateTrackParams state_params = PerfettoTeStateTrackParamsDefault();
  state_params.track.is_name_static = true;
  PerfettoTeStateTrackRegister(&my_state_track, "MyState",
                               PerfettoTeProcessTrackUuid(), state_params);

  PERFETTO_TE(cat1, PERFETTO_TE_STATE("RUNNING"),
              PERFETTO_TE_REGISTERED_TRACK(&my_state_track),
              PERFETTO_TE_NO_INTERN());

  PerfettoTeRegisteredTrackUnregister(&my_state_track);

  uint64_t kExpectedUuid =
      PerfettoTeStateTrackUuid("MyState", PerfettoTeProcessTrackUuid());

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  EXPECT_THAT(
      FieldView(data),
      AllOf(
          Contains(PbField(
              perfetto_protos_Trace_packet_field_number,
              AllFieldsWithId(
                  perfetto_protos_TracePacket_track_descriptor_field_number,
                  ElementsAre(MsgField(UnorderedElementsAre(
                      PbField(perfetto_protos_TrackDescriptor_uuid_field_number,
                              VarIntField(kExpectedUuid)),
                      PbField(
                          perfetto_protos_TrackDescriptor_static_name_field_number,
                          StringField("MyState")),
                      PbField(
                          perfetto_protos_TrackDescriptor_parent_uuid_field_number,
                          VarIntField(PerfettoTeProcessTrackUuid())),
                      PbField(
                          perfetto_protos_TrackDescriptor_state_field_number,
                          MsgField(_)))))))),
          Contains(PbField(
              perfetto_protos_Trace_packet_field_number,
              AllFieldsWithId(
                  perfetto_protos_TracePacket_track_event_field_number,
                  ElementsAre(AllOf(
                      AllFieldsWithId(
                          perfetto_protos_TrackEvent_type_field_number,
                          ElementsAre(VarIntField(
                              perfetto_protos_TrackEvent_TYPE_STATE))),
                      AllFieldsWithId(
                          perfetto_protos_TrackEvent_name_field_number,
                          ElementsAre(StringField("RUNNING"))),
                      AllFieldsWithId(
                          perfetto_protos_TrackEvent_track_uuid_field_number,
                          ElementsAre(VarIntField(kExpectedUuid))))))))));
}

TEST_F(SharedLibTrackEventTest, Scoped) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  {
    PERFETTO_TE_SCOPED(cat1, PERFETTO_TE_SLICE("slice"),
                       PERFETTO_TE_ARG_UINT64("arg_name", 42));
    PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("event"));
  }

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  auto trace_view = FieldView(data);
  auto it = trace_view.begin();
  for (; it != trace_view.end(); it++) {
    struct PerfettoPbDecoderField trace_field = *it;
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    if (track_event.size() == 0) {
      continue;
    }

    ASSERT_THAT(track_event,
                ElementsAre(AllFieldsWithId(
                    perfetto_protos_TrackEvent_type_field_number,
                    ElementsAre(VarIntField(
                        perfetto_protos_TrackEvent_TYPE_SLICE_BEGIN)))));
    IdFieldView name_iid_fields(
        track_event.front(), perfetto_protos_TrackEvent_name_iid_field_number);
    ASSERT_THAT(name_iid_fields, ElementsAre(VarIntField(_)));
    uint64_t name_iid = name_iid_fields.front().value.integer64;
    IdFieldView debug_annot_fields(
        track_event.front(),
        perfetto_protos_TrackEvent_debug_annotations_field_number);
    ASSERT_THAT(
        debug_annot_fields,
        ElementsAre(MsgField(UnorderedElementsAre(
            PbField(perfetto_protos_DebugAnnotation_name_iid_field_number,
                    VarIntField(_)),
            PbField(perfetto_protos_DebugAnnotation_uint_value_field_number,
                    VarIntField(42))))));
    uint64_t arg_name_iid =
        IdFieldView(debug_annot_fields.front(),
                    perfetto_protos_DebugAnnotation_name_iid_field_number)
            .front()
            .value.integer64;
    EXPECT_THAT(
        trace_field,
        AllFieldsWithId(
            perfetto_protos_TracePacket_interned_data_field_number,
            ElementsAre(AllOf(
                AllFieldsWithId(
                    perfetto_protos_InternedData_event_names_field_number,
                    ElementsAre(MsgField(UnorderedElementsAre(
                        PbField(perfetto_protos_EventName_iid_field_number,
                                VarIntField(name_iid)),
                        PbField(perfetto_protos_EventName_name_field_number,
                                StringField("slice")))))),
                AllFieldsWithId(
                    perfetto_protos_InternedData_debug_annotation_names_field_number,
                    ElementsAre(MsgField(UnorderedElementsAre(
                        PbField(
                            perfetto_protos_DebugAnnotationName_iid_field_number,
                            VarIntField(arg_name_iid)),
                        PbField(
                            perfetto_protos_DebugAnnotationName_name_field_number,
                            StringField("arg_name"))))))))));
    it++;
    break;
  }
  ASSERT_NE(it, trace_view.end());
  for (; it != trace_view.end(); it++) {
    struct PerfettoPbDecoderField trace_field = *it;
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    if (track_event.size() == 0) {
      continue;
    }
    ASSERT_THAT(track_event,
                ElementsAre(AllFieldsWithId(
                    perfetto_protos_TrackEvent_type_field_number,
                    ElementsAre(VarIntField(
                        perfetto_protos_TrackEvent_TYPE_INSTANT)))));
    IdFieldView name_iid_fields(
        track_event.front(), perfetto_protos_TrackEvent_name_iid_field_number);
    ASSERT_THAT(name_iid_fields, ElementsAre(VarIntField(_)));
    uint64_t name_iid = name_iid_fields.front().value.integer64;
    EXPECT_THAT(trace_field,
                AllFieldsWithId(
                    perfetto_protos_TracePacket_interned_data_field_number,
                    ElementsAre(AllFieldsWithId(
                        perfetto_protos_InternedData_event_names_field_number,
                        ElementsAre(MsgField(UnorderedElementsAre(
                            PbField(perfetto_protos_EventName_iid_field_number,
                                    VarIntField(name_iid)),
                            PbField(perfetto_protos_EventName_name_field_number,
                                    StringField("event")))))))));
    it++;
    break;
  }
  ASSERT_NE(it, trace_view.end());
  for (; it != trace_view.end(); it++) {
    struct PerfettoPbDecoderField trace_field = *it;
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    if (track_event.size() == 0) {
      continue;
    }
    ASSERT_THAT(track_event,
                ElementsAre(AllFieldsWithId(
                    perfetto_protos_TrackEvent_type_field_number,
                    ElementsAre(VarIntField(
                        perfetto_protos_TrackEvent_TYPE_SLICE_END)))));
    IdFieldView debug_annot_fields(
        track_event.front(),
        perfetto_protos_TrackEvent_debug_annotations_field_number);
    ASSERT_THAT(debug_annot_fields, ElementsAre());
    it++;
    break;
  }
}

TEST_F(SharedLibTrackEventTest, ScopedDisabled) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_disabled_category("cat1")
                                       .Build();
  // Check that the PERFETTO_TE_SCOPED macro does not have any effect if the
  // category is disabled.
  {
    PERFETTO_TE_SCOPED(cat1, PERFETTO_TE_SLICE("slice"));
  }

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  auto trace_view = FieldView(data);
  auto it = trace_view.begin();
  for (; it != trace_view.end(); it++) {
    struct PerfettoPbDecoderField trace_field = *it;
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    ASSERT_EQ(track_event.size(), 0u);
  }
}

TEST_F(SharedLibTrackEventTest, ScopedSingleLine) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  // Check that the PERFETTO_TE_SCOPED macro is expanded into a single
  // statement. Emitting the end event should not escape
  if (false)
    PERFETTO_TE_SCOPED(cat1, PERFETTO_TE_SLICE("slice"));

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  auto trace_view = FieldView(data);
  auto it = trace_view.begin();
  for (; it != trace_view.end(); it++) {
    struct PerfettoPbDecoderField trace_field = *it;
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    ASSERT_EQ(track_event.size(), 0u);
  }
}

TEST_F(SharedLibTrackEventTest, ScopedCapture) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  // Check that the PERFETTO_TE_SCOPED macro can capture variables.
  uint64_t value = 42;
  {
    PERFETTO_TE_SCOPED(cat1, PERFETTO_TE_SLICE("slice"),
                       PERFETTO_TE_ARG_UINT64("arg_name", value));
  }

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  auto trace_view = FieldView(data);
  auto it = trace_view.begin();
  for (; it != trace_view.end(); it++) {
    struct PerfettoPbDecoderField trace_field = *it;
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    if (track_event.size() == 0) {
      continue;
    }

    ASSERT_THAT(track_event,
                ElementsAre(AllFieldsWithId(
                    perfetto_protos_TrackEvent_type_field_number,
                    ElementsAre(VarIntField(
                        perfetto_protos_TrackEvent_TYPE_SLICE_BEGIN)))));
    IdFieldView name_iid_fields(
        track_event.front(), perfetto_protos_TrackEvent_name_iid_field_number);
    ASSERT_THAT(name_iid_fields, ElementsAre(VarIntField(_)));
    uint64_t name_iid = name_iid_fields.front().value.integer64;
    IdFieldView debug_annot_fields(
        track_event.front(),
        perfetto_protos_TrackEvent_debug_annotations_field_number);
    ASSERT_THAT(
        debug_annot_fields,
        ElementsAre(MsgField(UnorderedElementsAre(
            PbField(perfetto_protos_DebugAnnotation_name_iid_field_number,
                    VarIntField(_)),
            PbField(perfetto_protos_DebugAnnotation_uint_value_field_number,
                    VarIntField(42))))));
    uint64_t arg_name_iid =
        IdFieldView(debug_annot_fields.front(),
                    perfetto_protos_DebugAnnotation_name_iid_field_number)
            .front()
            .value.integer64;
    EXPECT_THAT(
        trace_field,
        AllFieldsWithId(
            perfetto_protos_TracePacket_interned_data_field_number,
            ElementsAre(AllOf(
                AllFieldsWithId(
                    perfetto_protos_InternedData_event_names_field_number,
                    ElementsAre(MsgField(UnorderedElementsAre(
                        PbField(perfetto_protos_EventName_iid_field_number,
                                VarIntField(name_iid)),
                        PbField(perfetto_protos_EventName_name_field_number,
                                StringField("slice")))))),
                AllFieldsWithId(
                    perfetto_protos_InternedData_debug_annotation_names_field_number,
                    ElementsAre(MsgField(UnorderedElementsAre(
                        PbField(
                            perfetto_protos_DebugAnnotationName_iid_field_number,
                            VarIntField(arg_name_iid)),
                        PbField(
                            perfetto_protos_DebugAnnotationName_name_field_number,
                            StringField("arg_name"))))))))));
    it++;
    break;
  }
  ASSERT_NE(it, trace_view.end());
  for (; it != trace_view.end(); it++) {
    struct PerfettoPbDecoderField trace_field = *it;
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    if (track_event.size() == 0) {
      continue;
    }
    ASSERT_THAT(track_event,
                ElementsAre(AllFieldsWithId(
                    perfetto_protos_TrackEvent_type_field_number,
                    ElementsAre(VarIntField(
                        perfetto_protos_TrackEvent_TYPE_SLICE_END)))));
    IdFieldView debug_annot_fields(
        track_event.front(),
        perfetto_protos_TrackEvent_debug_annotations_field_number);
    ASSERT_THAT(debug_annot_fields, ElementsAre());
    it++;
    break;
  }
}

TEST_F(SharedLibTrackEventTest, ScopedFunc) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  // Check that using __func__ works as expected.
  {
    PERFETTO_TE_SCOPED(cat1, PERFETTO_TE_SLICE(__func__));
  }

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  auto trace_view = FieldView(data);
  auto it = trace_view.begin();
  for (; it != trace_view.end(); it++) {
    struct PerfettoPbDecoderField trace_field = *it;
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    if (track_event.size() == 0) {
      continue;
    }

    ASSERT_THAT(track_event,
                ElementsAre(AllFieldsWithId(
                    perfetto_protos_TrackEvent_type_field_number,
                    ElementsAre(VarIntField(
                        perfetto_protos_TrackEvent_TYPE_SLICE_BEGIN)))));
    IdFieldView name_iid_fields(
        track_event.front(), perfetto_protos_TrackEvent_name_iid_field_number);
    ASSERT_THAT(name_iid_fields, ElementsAre(VarIntField(_)));
    uint64_t name_iid = name_iid_fields.front().value.integer64;
    EXPECT_THAT(trace_field,
                AllFieldsWithId(
                    perfetto_protos_TracePacket_interned_data_field_number,
                    ElementsAre(AllFieldsWithId(
                        perfetto_protos_InternedData_event_names_field_number,
                        ElementsAre(MsgField(UnorderedElementsAre(
                            PbField(perfetto_protos_EventName_iid_field_number,
                                    VarIntField(name_iid)),
                            PbField(perfetto_protos_EventName_name_field_number,
                                    StringField(__func__)))))))));
    it++;
    break;
  }
  ASSERT_NE(it, trace_view.end());
  for (; it != trace_view.end(); it++) {
    struct PerfettoPbDecoderField trace_field = *it;
    ASSERT_THAT(trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                     MsgField(_)));
    IdFieldView track_event(
        trace_field, perfetto_protos_TracePacket_track_event_field_number);
    if (track_event.size() == 0) {
      continue;
    }
    ASSERT_THAT(track_event,
                ElementsAre(AllFieldsWithId(
                    perfetto_protos_TrackEvent_type_field_number,
                    ElementsAre(VarIntField(
                        perfetto_protos_TrackEvent_TYPE_SLICE_END)))));
    IdFieldView debug_annot_fields(
        track_event.front(),
        perfetto_protos_TrackEvent_debug_annotations_field_number);
    ASSERT_THAT(debug_annot_fields, ElementsAre());
    it++;
    break;
  }
}

TEST_F(SharedLibTrackEventTest, TrackEventHlProtoFieldString) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  PERFETTO_TE(
      cat1, PERFETTO_TE_INSTANT("event"),
      PERFETTO_TE_PROTO_FIELDS(PERFETTO_TE_PROTO_FIELD_NESTED(
          perfetto_protos_TrackEvent_debug_annotations_field_number,
          PERFETTO_TE_PROTO_FIELD_CSTR(
              perfetto_protos_DebugAnnotation_name_field_number, "name"),
          PERFETTO_TE_PROTO_FIELD_VARINT(
              perfetto_protos_DebugAnnotation_uint_value_field_number, 42))));

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  EXPECT_THAT(
      FieldView(data),
      Contains(PbField(
          perfetto_protos_Trace_packet_field_number,
          AllFieldsWithId(
              perfetto_protos_TracePacket_track_event_field_number,
              ElementsAre(AllFieldsWithId(
                  perfetto_protos_TrackEvent_debug_annotations_field_number,
                  ElementsAre(MsgField(UnorderedElementsAre(
                      PbField(perfetto_protos_DebugAnnotation_name_field_number,
                              StringField("name")),
                      PbField(
                          perfetto_protos_DebugAnnotation_uint_value_field_number,
                          VarIntField(42)))))))))));
}

TEST_F(SharedLibTrackEventTest, TrackEventHlNestedTrack) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  PerfettoTeRegisteredTrack my_named_track;
  PerfettoTeNamedTrackRegister(&my_named_track, "registered_track1", 0,
                               PerfettoTeProcessTrackUuid(),
                               PerfettoTeNamedTrackParamsDefault());

  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("event1"),
              PERFETTO_TE_NESTED_TRACKS(
                  PERFETTO_TE_NESTED_TRACK_PROCESS(),
                  PERFETTO_TE_NESTED_TRACK_NAMED("track_name1", 1)));
  PERFETTO_TE(cat1, PERFETTO_TE_COUNTER(),
              PERFETTO_TE_NESTED_TRACKS(
                  PERFETTO_TE_NESTED_TRACK_REGISTERED(&my_named_track),
                  PERFETTO_TE_NESTED_TRACK_COUNTER("counter_name")),
              PERFETTO_TE_INT_COUNTER(42));

  PerfettoTeRegisteredTrackUnregister(&my_named_track);

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();

  std::optional<uint64_t> instant_track_uuid = 0;
  std::optional<uint64_t> counter_track_uuid = 0;

  std::optional<uint64_t> track_name1_uuid = 0;
  std::optional<uint64_t> track_name1_parent_uuid = 0;
  std::optional<uint64_t> process_uuid = 0;
  std::optional<uint64_t> registered_track_uuid = 0;
  std::optional<uint64_t> counter_uuid = 0;
  std::optional<uint64_t> counter_parent_uuid = 0;

  auto trace_view = FieldView(data);
  for (auto trace_field = trace_view.begin(); trace_field != trace_view.end();
       trace_field++) {
    ASSERT_THAT(*trace_field, PbField(perfetto_protos_Trace_packet_field_number,
                                      MsgField(_)));
    auto packet_view = FieldView(*trace_field);
    for (auto it = packet_view.begin(); it != packet_view.end(); it++) {
      struct PerfettoPbDecoderField packet_field = *it;
      if (packet_field.id ==
          perfetto_protos_TracePacket_track_event_field_number) {
        ASSERT_THAT(
            packet_field,
            PbField(perfetto_protos_TracePacket_track_event_field_number,
                    MsgField(_)));
        IdFieldView track_uuid_field(
            packet_field, perfetto_protos_TrackEvent_track_uuid_field_number);
        ASSERT_THAT(track_uuid_field, ElementsAre(VarIntField(_)));

        IdFieldView type_field(packet_field,
                               perfetto_protos_TrackEvent_type_field_number);
        ASSERT_THAT(type_field, ElementsAre(VarIntField(_)));

        if (type_field.front().value.integer64 ==
            perfetto_protos_TrackEvent_TYPE_COUNTER) {
          counter_track_uuid = track_uuid_field.front().value.integer64;
        } else if (type_field.front().value.integer64 ==
                   perfetto_protos_TrackEvent_TYPE_INSTANT) {
          instant_track_uuid = track_uuid_field.front().value.integer64;
        }
      } else if (packet_field.id ==
                 perfetto_protos_TracePacket_track_descriptor_field_number) {
        ASSERT_THAT(
            packet_field,
            PbField(perfetto_protos_TracePacket_track_descriptor_field_number,
                    MsgField(_)));
        IdFieldView uuid_field(
            packet_field, perfetto_protos_TrackDescriptor_uuid_field_number);
        ASSERT_THAT(uuid_field, ElementsAre(VarIntField(_)));

        IdFieldView process_field(
            packet_field, perfetto_protos_TrackDescriptor_process_field_number);
        IdFieldView counter_field(
            packet_field, perfetto_protos_TrackDescriptor_counter_field_number);
        IdFieldView name_field(
            packet_field, perfetto_protos_TrackDescriptor_name_field_number);
        IdFieldView static_name_field(
            packet_field,
            perfetto_protos_TrackDescriptor_static_name_field_number);
        IdFieldView parent_uuid_field(
            packet_field,
            perfetto_protos_TrackDescriptor_parent_uuid_field_number);

        if (process_field.size() == 1) {
          process_uuid = uuid_field.front().value.integer64;
        } else if (counter_field.size() == 1) {
          ASSERT_THAT(parent_uuid_field, ElementsAre(VarIntField(_)));

          counter_uuid = uuid_field.front().value.integer64;
          counter_parent_uuid = parent_uuid_field.front().value.integer64;
        } else if (name_field.size() == 1 || static_name_field.size() == 1) {
          auto& field = name_field.size() == 1 ? name_field : static_name_field;
          ASSERT_THAT(parent_uuid_field, ElementsAre(VarIntField(_)));
          ASSERT_THAT(field.front(), StringField(_));

          std::string_view name(reinterpret_cast<const char*>(
                                    field.front().value.delimited.start),
                                field.front().value.delimited.len);
          if (name == "track_name1") {
            track_name1_uuid = uuid_field.front().value.integer64;
            track_name1_parent_uuid = parent_uuid_field.front().value.integer64;
          } else if (name == "registered_track1") {
            registered_track_uuid = uuid_field.front().value.integer64;
          }
        }
      }
    }
  }

  EXPECT_NE(instant_track_uuid, std::nullopt);
  EXPECT_NE(track_name1_parent_uuid, std::nullopt);
  EXPECT_NE(counter_track_uuid, std::nullopt);
  EXPECT_NE(counter_parent_uuid, std::nullopt);

  EXPECT_EQ(instant_track_uuid, track_name1_uuid);
  EXPECT_EQ(track_name1_parent_uuid, process_uuid);
  EXPECT_EQ(counter_track_uuid, counter_uuid);
  EXPECT_EQ(counter_parent_uuid, registered_track_uuid);
}

TEST_F(SharedLibTrackEventTest, TrackEventHlNestedTrackOrdered) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("event"),
              PERFETTO_TE_NESTED_TRACKS(
                  PERFETTO_TE_NESTED_TRACK_PROCESS(),
                  PERFETTO_TE_NESTED_TRACK_NAMED_ORDERED(
                      "parent", 0, 0, PERFETTO_TE_HL_CHILD_ORDERING_EXPLICIT),
                  PERFETTO_TE_NESTED_TRACK_NAMED_ORDERED("child", 0, 7, 0)));

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();

  // The parent track descriptor declares explicit child ordering.
  EXPECT_THAT(
      FieldView(data),
      Contains(PbField(
          perfetto_protos_Trace_packet_field_number,
          AllFieldsWithId(
              perfetto_protos_TracePacket_track_descriptor_field_number,
              ElementsAre(MsgField(AllOf(
                  Contains(
                      PbField(perfetto_protos_TrackDescriptor_name_field_number,
                              StringField("parent"))),
                  Contains(PbField(
                      perfetto_protos_TrackDescriptor_child_ordering_field_number,
                      VarIntField(
                          perfetto_protos_TrackDescriptor_EXPLICIT))))))))));
  // The child track descriptor carries its sibling order rank.
  EXPECT_THAT(
      FieldView(data),
      Contains(PbField(
          perfetto_protos_Trace_packet_field_number,
          AllFieldsWithId(
              perfetto_protos_TracePacket_track_descriptor_field_number,
              ElementsAre(MsgField(AllOf(
                  Contains(
                      PbField(perfetto_protos_TrackDescriptor_name_field_number,
                              StringField("child"))),
                  Contains(PbField(
                      perfetto_protos_TrackDescriptor_sibling_order_rank_field_number,
                      VarIntField(7))))))))));
}

TEST_F(SharedLibTrackEventTest, TrackEventHlNestedTrackMerged) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  PERFETTO_TE(
      cat1, PERFETTO_TE_INSTANT("event1"),
      PERFETTO_TE_NESTED_TRACKS(
          PERFETTO_TE_NESTED_TRACK_PROCESS(),
          PERFETTO_TE_NESTED_TRACK_NAMED_MERGED(
              "str_keyed", 0,
              PERFETTO_TE_HL_SIBLING_MERGE_BEHAVIOR_BY_SIBLING_MERGE_KEY,
              "merge_group_a", 0)));
  PERFETTO_TE(
      cat1, PERFETTO_TE_INSTANT("event2"),
      PERFETTO_TE_NESTED_TRACKS(
          PERFETTO_TE_NESTED_TRACK_PROCESS(),
          PERFETTO_TE_NESTED_TRACK_NAMED_MERGED(
              "int_keyed", 1,
              PERFETTO_TE_HL_SIBLING_MERGE_BEHAVIOR_BY_SIBLING_MERGE_KEY,
              PERFETTO_NULL, 42)));

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();

  // The string-keyed track carries the behavior and the string key.
  EXPECT_THAT(
      FieldView(data),
      Contains(PbField(
          perfetto_protos_Trace_packet_field_number,
          AllFieldsWithId(
              perfetto_protos_TracePacket_track_descriptor_field_number,
              ElementsAre(MsgField(AllOf(
                  Contains(
                      PbField(perfetto_protos_TrackDescriptor_name_field_number,
                              StringField("str_keyed"))),
                  Contains(PbField(
                      perfetto_protos_TrackDescriptor_sibling_merge_behavior_field_number,
                      VarIntField(
                          perfetto_protos_TrackDescriptor_SIBLING_MERGE_BEHAVIOR_BY_SIBLING_MERGE_KEY))),
                  Contains(PbField(
                      perfetto_protos_TrackDescriptor_sibling_merge_key_field_number,
                      StringField("merge_group_a"))))))))));
  // The integer-keyed track carries the behavior and the integer key.
  EXPECT_THAT(
      FieldView(data),
      Contains(PbField(
          perfetto_protos_Trace_packet_field_number,
          AllFieldsWithId(
              perfetto_protos_TracePacket_track_descriptor_field_number,
              ElementsAre(MsgField(AllOf(
                  Contains(
                      PbField(perfetto_protos_TrackDescriptor_name_field_number,
                              StringField("int_keyed"))),
                  Contains(PbField(
                      perfetto_protos_TrackDescriptor_sibling_merge_behavior_field_number,
                      VarIntField(
                          perfetto_protos_TrackDescriptor_SIBLING_MERGE_BEHAVIOR_BY_SIBLING_MERGE_KEY))),
                  Contains(PbField(
                      perfetto_protos_TrackDescriptor_sibling_merge_key_int_field_number,
                      VarIntField(42))))))))));
}

TEST_F(SharedLibTrackEventTest, TrackEventHlCorrelationId) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("event1"),
              PERFETTO_TE_CORRELATION_ID(1234));
  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("event2"),
              PERFETTO_TE_CORRELATION_ID_STR("req-5678"));

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();

  EXPECT_THAT(
      FieldView(data),
      Contains(PbField(
          perfetto_protos_Trace_packet_field_number,
          AllFieldsWithId(
              perfetto_protos_TracePacket_track_event_field_number,
              ElementsAre(AllFieldsWithId(
                  perfetto_protos_TrackEvent_correlation_id_field_number,
                  ElementsAre(VarIntField(1234))))))));
  EXPECT_THAT(
      FieldView(data),
      Contains(PbField(
          perfetto_protos_Trace_packet_field_number,
          AllFieldsWithId(
              perfetto_protos_TracePacket_track_event_field_number,
              ElementsAre(AllFieldsWithId(
                  perfetto_protos_TrackEvent_correlation_id_str_field_number,
                  ElementsAre(StringField("req-5678"))))))));
}

TEST_F(SharedLibTrackEventTest, TrackEventIsCategoryEnabled) {
  ASSERT_FALSE(PERFETTO_TE_IS_CATEGORY_ENABLED(cat1));

  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("cat1")
                                       .add_disabled_category("*")
                                       .Build();

  EXPECT_TRUE(PERFETTO_TE_IS_CATEGORY_ENABLED(cat1));
  EXPECT_FALSE(PERFETTO_TE_IS_CATEGORY_ENABLED(cat2));

  tracing_session.StopBlocking();

  EXPECT_FALSE(PERFETTO_TE_IS_CATEGORY_ENABLED(cat1));
}

TEST_F(SharedLibTrackEventTest, TrackEventHlRegisteredCounterParams) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  const char* categories[] = {"cat_a", "cat_b"};
  PerfettoTeCounterTrackParams params = PerfettoTeCounterTrackParamsDefault();
  params.track.is_name_static = true;
  params.track.description = "Counter desc";
  params.track.sibling_order_rank = -5;
  params.categories = categories;
  params.num_categories = 2;
  params.unit = perfetto_protos_CounterDescriptor_UNIT_SIZE_BYTES;
  params.unit_name = "custom_bytes";
  params.unit_multiplier = 1024;
  params.is_incremental = true;
  params.y_axis_share_key = "mem_group";

  PerfettoTeRegisteredTrack my_counter;
  PerfettoTeCounterTrackRegister(&my_counter, "MemCounter",
                                 PerfettoTeProcessTrackUuid(), params);

  PERFETTO_TE(cat1, PERFETTO_TE_COUNTER(),
              PERFETTO_TE_REGISTERED_TRACK(&my_counter),
              PERFETTO_TE_INT_COUNTER(10));

  PerfettoTeRegisteredTrackUnregister(&my_counter);

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  EXPECT_THAT(
      FieldView(data),
      Contains(PbField(
          perfetto_protos_Trace_packet_field_number,
          AllFieldsWithId(
              perfetto_protos_TracePacket_track_descriptor_field_number,
              ElementsAre(MsgField(UnorderedElementsAre(
                  PbField(perfetto_protos_TrackDescriptor_uuid_field_number,
                          VarIntField(PerfettoTeCounterTrackUuid(
                              "MemCounter", PerfettoTeProcessTrackUuid()))),
                  PbField(
                      perfetto_protos_TrackDescriptor_parent_uuid_field_number,
                      VarIntField(PerfettoTeProcessTrackUuid())),
                  PbField(
                      perfetto_protos_TrackDescriptor_static_name_field_number,
                      StringField("MemCounter")),
                  PbField(
                      perfetto_protos_TrackDescriptor_description_field_number,
                      StringField("Counter desc")),
                  PbField(
                      perfetto_protos_TrackDescriptor_sibling_order_rank_field_number,
                      VarIntField(static_cast<uint64_t>(int64_t{-5}))),
                  PbField(
                      perfetto_protos_TrackDescriptor_counter_field_number,
                      MsgField(UnorderedElementsAre(
                          PbField(
                              perfetto_protos_CounterDescriptor_categories_field_number,
                              StringField("cat_a")),
                          PbField(
                              perfetto_protos_CounterDescriptor_categories_field_number,
                              StringField("cat_b")),
                          PbField(
                              perfetto_protos_CounterDescriptor_unit_field_number,
                              VarIntField(
                                  perfetto_protos_CounterDescriptor_UNIT_SIZE_BYTES)),
                          PbField(
                              perfetto_protos_CounterDescriptor_unit_name_field_number,
                              StringField("custom_bytes")),
                          PbField(
                              perfetto_protos_CounterDescriptor_unit_multiplier_field_number,
                              VarIntField(1024)),
                          PbField(
                              perfetto_protos_CounterDescriptor_is_incremental_field_number,
                              VarIntField(1)),
                          PbField(
                              perfetto_protos_CounterDescriptor_y_axis_share_key_field_number,
                              StringField("mem_group"))))))))))));
}

TEST_F(SharedLibTrackEventTest, TrackEventHlRegisteredNamedAndStateParams) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  PerfettoTeNamedTrackParams named_str_params =
      PerfettoTeNamedTrackParamsDefault();
  named_str_params.track.is_name_static = true;
  named_str_params.track.description = "Named desc";
  named_str_params.track.sibling_order_rank = 3;
  named_str_params.track.child_ordering =
      perfetto_protos_TrackDescriptor_EXPLICIT;
  named_str_params.track.sibling_merge_behavior =
      perfetto_protos_TrackDescriptor_SIBLING_MERGE_BEHAVIOR_BY_SIBLING_MERGE_KEY;
  named_str_params.track.sibling_merge_key_str = "pool_a";

  PerfettoTeNamedTrackParams named_int_params =
      PerfettoTeNamedTrackParamsDefault();
  named_int_params.track.sibling_merge_behavior =
      perfetto_protos_TrackDescriptor_SIBLING_MERGE_BEHAVIOR_BY_SIBLING_MERGE_KEY;
  named_int_params.track.sibling_merge_key_int = 77;

  PerfettoTeStateTrackParams state_params = PerfettoTeStateTrackParamsDefault();
  state_params.track.description = "State desc";
  state_params.track.sibling_order_rank = 9;

  PerfettoTeRegisteredTrack named_str_track;
  PerfettoTeRegisteredTrack named_int_track;
  PerfettoTeRegisteredTrack state_track;
  PerfettoTeNamedTrackRegister(&named_str_track, "NamedStr", 1,
                               PerfettoTeProcessTrackUuid(), named_str_params);
  PerfettoTeNamedTrackRegister(&named_int_track, "NamedInt", 2,
                               PerfettoTeProcessTrackUuid(), named_int_params);
  PerfettoTeStateTrackRegister(&state_track, "StateX",
                               PerfettoTeProcessTrackUuid(), state_params);

  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("ev1"),
              PERFETTO_TE_REGISTERED_TRACK(&named_str_track));
  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("ev2"),
              PERFETTO_TE_REGISTERED_TRACK(&named_int_track));
  PERFETTO_TE(cat1, PERFETTO_TE_STATE("ACTIVE"),
              PERFETTO_TE_REGISTERED_TRACK(&state_track));

  PerfettoTeRegisteredTrackUnregister(&named_str_track);
  PerfettoTeRegisteredTrackUnregister(&named_int_track);
  PerfettoTeRegisteredTrackUnregister(&state_track);

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  EXPECT_THAT(
      FieldView(data),
      AllOf(
          Contains(PbField(
              perfetto_protos_Trace_packet_field_number,
              AllFieldsWithId(
                  perfetto_protos_TracePacket_track_descriptor_field_number,
                  ElementsAre(MsgField(UnorderedElementsAre(
                      PbField(
                          perfetto_protos_TrackDescriptor_uuid_field_number,
                          VarIntField(PerfettoTeNamedTrackUuid(
                              "NamedStr", 1, PerfettoTeProcessTrackUuid()))),
                      PbField(
                          perfetto_protos_TrackDescriptor_parent_uuid_field_number,
                          VarIntField(PerfettoTeProcessTrackUuid())),
                      PbField(
                          perfetto_protos_TrackDescriptor_static_name_field_number,
                          StringField("NamedStr")),
                      PbField(
                          perfetto_protos_TrackDescriptor_description_field_number,
                          StringField("Named desc")),
                      PbField(
                          perfetto_protos_TrackDescriptor_sibling_order_rank_field_number,
                          VarIntField(3)),
                      PbField(
                          perfetto_protos_TrackDescriptor_child_ordering_field_number,
                          VarIntField(
                              perfetto_protos_TrackDescriptor_EXPLICIT)),
                      PbField(
                          perfetto_protos_TrackDescriptor_sibling_merge_behavior_field_number,
                          VarIntField(
                              perfetto_protos_TrackDescriptor_SIBLING_MERGE_BEHAVIOR_BY_SIBLING_MERGE_KEY)),
                      PbField(
                          perfetto_protos_TrackDescriptor_sibling_merge_key_field_number,
                          StringField("pool_a")))))))),
          Contains(PbField(
              perfetto_protos_Trace_packet_field_number,
              AllFieldsWithId(
                  perfetto_protos_TracePacket_track_descriptor_field_number,
                  ElementsAre(MsgField(UnorderedElementsAre(
                      PbField(
                          perfetto_protos_TrackDescriptor_uuid_field_number,
                          VarIntField(PerfettoTeNamedTrackUuid(
                              "NamedInt", 2, PerfettoTeProcessTrackUuid()))),
                      PbField(
                          perfetto_protos_TrackDescriptor_parent_uuid_field_number,
                          VarIntField(PerfettoTeProcessTrackUuid())),
                      PbField(perfetto_protos_TrackDescriptor_name_field_number,
                              StringField("NamedInt")),
                      PbField(
                          perfetto_protos_TrackDescriptor_sibling_merge_behavior_field_number,
                          VarIntField(
                              perfetto_protos_TrackDescriptor_SIBLING_MERGE_BEHAVIOR_BY_SIBLING_MERGE_KEY)),
                      PbField(
                          perfetto_protos_TrackDescriptor_sibling_merge_key_int_field_number,
                          VarIntField(77)))))))),
          Contains(PbField(
              perfetto_protos_Trace_packet_field_number,
              AllFieldsWithId(
                  perfetto_protos_TracePacket_track_descriptor_field_number,
                  ElementsAre(MsgField(UnorderedElementsAre(
                      PbField(perfetto_protos_TrackDescriptor_uuid_field_number,
                              VarIntField(PerfettoTeStateTrackUuid(
                                  "StateX", PerfettoTeProcessTrackUuid()))),
                      PbField(
                          perfetto_protos_TrackDescriptor_parent_uuid_field_number,
                          VarIntField(PerfettoTeProcessTrackUuid())),
                      PbField(perfetto_protos_TrackDescriptor_name_field_number,
                              StringField("StateX")),
                      PbField(
                          perfetto_protos_TrackDescriptor_description_field_number,
                          StringField("State desc")),
                      PbField(
                          perfetto_protos_TrackDescriptor_sibling_order_rank_field_number,
                          VarIntField(9)),
                      PbField(
                          perfetto_protos_TrackDescriptor_state_field_number,
                          MsgField(_))))))))));
}

TEST_F(SharedLibTrackEventTest, SlowAndDebugTagsDisabledByDefault) {
  const char* debug_tags[] = {"debug"};
  const char* slow_tags[] = {"slow"};
  struct PerfettoTeCategory plain = {
      &perfetto_atomic_false, nullptr, {"pref.plain", nullptr, nullptr, 0}, 0};
  struct PerfettoTeCategory dbg = {
      &perfetto_atomic_false, nullptr, {"pref.dbg", nullptr, debug_tags, 1}, 0};
  struct PerfettoTeCategory slow = {
      &perfetto_atomic_false, nullptr, {"pref.slow", nullptr, slow_tags, 1}, 0};
  struct PerfettoTeCategory* cats[] = {&plain, &dbg, &slow};
  PerfettoTeRegisterCategories(cats, 3);

  // Prefix pattern leaves slow and debug categories disabled by default.
  {
    TracingSession s = TracingSession::Builder()
                           .set_data_source_name("track_event")
                           .add_enabled_category("pref*")
                           .Build();
    EXPECT_TRUE(PERFETTO_TE_IS_CATEGORY_ENABLED(plain));
    EXPECT_FALSE(PERFETTO_TE_IS_CATEGORY_ENABLED(dbg));
    EXPECT_FALSE(PERFETTO_TE_IS_CATEGORY_ENABLED(slow));
  }

  // Exact category name still enables a debug-tagged category.
  {
    TracingSession s = TracingSession::Builder()
                           .set_data_source_name("track_event")
                           .add_enabled_category("pref.dbg")
                           .Build();
    EXPECT_FALSE(PERFETTO_TE_IS_CATEGORY_ENABLED(plain));
    EXPECT_TRUE(PERFETTO_TE_IS_CATEGORY_ENABLED(dbg));
    EXPECT_FALSE(PERFETTO_TE_IS_CATEGORY_ENABLED(slow));
  }

  // Explicit enabled_tags enables matching tagged categories.
  {
    TracingSession s = TracingSession::Builder()
                           .set_data_source_name("track_event")
                           .add_enabled_tag("debug")
                           .Build();
    EXPECT_FALSE(PERFETTO_TE_IS_CATEGORY_ENABLED(plain));
    EXPECT_TRUE(PERFETTO_TE_IS_CATEGORY_ENABLED(dbg));
    EXPECT_FALSE(PERFETTO_TE_IS_CATEGORY_ENABLED(slow));
  }

  // Unrelated enabled_tags still leaves slow and debug categories disabled.
  {
    TracingSession s = TracingSession::Builder()
                           .set_data_source_name("track_event")
                           .add_enabled_category("pref*")
                           .add_enabled_tag("other")
                           .Build();
    EXPECT_TRUE(PERFETTO_TE_IS_CATEGORY_ENABLED(plain));
    EXPECT_FALSE(PERFETTO_TE_IS_CATEGORY_ENABLED(dbg));
    EXPECT_FALSE(PERFETTO_TE_IS_CATEGORY_ENABLED(slow));
  }

  // Explicit disabled_tags overrides the default slow/debug disable list.
  {
    TracingSession s = TracingSession::Builder()
                           .set_data_source_name("track_event")
                           .add_enabled_category("pref*")
                           .add_disabled_tag("other")
                           .Build();
    EXPECT_TRUE(PERFETTO_TE_IS_CATEGORY_ENABLED(plain));
    EXPECT_TRUE(PERFETTO_TE_IS_CATEGORY_ENABLED(dbg));
    EXPECT_TRUE(PERFETTO_TE_IS_CATEGORY_ENABLED(slow));
  }

  PerfettoTeUnregisterCategories(cats, 3);
}

TEST_F(SharedLibTrackEventTest, TracingSessionErrorCallback) {
  struct CallbackState {
    WaitableEvent called;
    uint32_t code = PERFETTO_TRACING_ERROR_UNSPECIFIED;
    std::string message;
  } cb_state;

  struct PerfettoTracingSessionImpl* ts =
      PerfettoTracingSessionCreate(PERFETTO_BACKEND_IN_PROCESS);
  ASSERT_NE(ts, nullptr);
  PerfettoTracingSessionSetErrorCb(
      ts,
      [](struct PerfettoTracingSessionImpl*, uint32_t code, const char* message,
         void* user_arg) {
        auto* state = static_cast<CallbackState*>(user_arg);
        state->code = code;
        state->message = message ? message : "";
        state->called.Notify();
      },
      &cb_state);

  // Requesting a duration_ms above the service limit makes EnableTracing() fail
  // asynchronously with TRACING_FAILED and wake up StartBlocking().
  struct PerfettoPbMsgWriter writer;
  struct PerfettoHeapBuffer* hb = PerfettoHeapBufferCreate(&writer);
  struct perfetto_protos_TraceConfig invalid_dur_cfg;
  PerfettoPbMsgInit(&invalid_dur_cfg.msg, &writer);
  perfetto_protos_TraceConfig_set_duration_ms(&invalid_dur_cfg, UINT32_MAX);
  size_t cfg_size = PerfettoPbMsgWriterGetWrittenSize(&writer);
  std::vector<uint8_t> cfg_bytes(cfg_size);
  PerfettoHeapBufferCopyInto(hb, &writer, cfg_bytes.data(), cfg_size);
  PerfettoHeapBufferDestroy(hb, &writer);

  ASSERT_TRUE(PerfettoTracingSessionSetup(ts, cfg_bytes.data(), cfg_size, -1));
  PerfettoTracingSessionStartBlocking(ts);

  cb_state.called.WaitForNotification();
  EXPECT_EQ(cb_state.code, PERFETTO_TRACING_ERROR_TRACING_FAILED);
  EXPECT_FALSE(cb_state.message.empty());

  // Clear the callback and synchronize the consumer thread before cb_state
  // goes out of scope so teardown disconnect cannot invoke it on dead stack.
  PerfettoTracingSessionSetErrorCb(ts, nullptr, nullptr);
  PerfettoTracingSessionStopBlocking(ts);
  PerfettoTracingSessionDestroy(ts);
}

TEST_F(SharedLibTrackEventTest, TrackEventHlEventCallback) {
  bool disabled_cb_called = false;
  PERFETTO_TE(cat2, PERFETTO_TE_INSTANT("disabled"),
              PERFETTO_TE_EVENT_CALLBACK(
                  [](struct PerfettoTeHlEventContext*, void* arg) {
                    *static_cast<bool*>(arg) = true;
                  },
                  &disabled_cb_called));
  EXPECT_FALSE(disabled_cb_called);

  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("cat1")
                                       .add_disabled_category("*")
                                       .Build();

  struct CbArgs {
    int ptr_target = 0;
  } cb_args;

  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("cb_event"),
              PERFETTO_TE_ARG_STRING_LEN("direct", "prefix-tail", 6),
              PERFETTO_TE_EVENT_CALLBACK(
                  [](struct PerfettoTeHlEventContext* ctx, void* arg) {
                    auto* a = static_cast<CbArgs*>(arg);
                    char scratch[32];
                    snprintf(scratch, sizeof(scratch), "dyn-1-ignored");
                    PerfettoTeHlEventContextAddExtra(
                        ctx, PERFETTO_TE_ARG_STRING_LEN("s1", scratch, 5));
                    // Overwrite scratch immediately to confirm the first string
                    // was copied into the trace buffer.
                    snprintf(scratch, sizeof(scratch), "dyn-%d", 2);
                    PerfettoTeHlEventContextAddExtra(
                        ctx, PERFETTO_TE_ARG_STRING("s2", scratch));
                    memset(scratch, 0, sizeof(scratch));

                    PerfettoTeHlEventContextAddExtra(
                        ctx, PERFETTO_TE_ARG_BOOL("b", true));
                    PerfettoTeHlEventContextAddExtra(
                        ctx, PERFETTO_TE_ARG_UINT64("u", 42u));
                    PerfettoTeHlEventContextAddExtra(
                        ctx, PERFETTO_TE_ARG_INT64("i", -7));
                    PerfettoTeHlEventContextAddExtra(
                        ctx, PERFETTO_TE_ARG_DOUBLE("d", 1.5));
                    PerfettoTeHlEventContextAddExtra(
                        ctx,
                        PERFETTO_TE_ARG_POINTER(
                            "p", reinterpret_cast<uintptr_t>(&a->ptr_target)));
                    PerfettoTeHlEventContextAddExtra(
                        ctx, PERFETTO_TE_FLOW(PerfettoTeGlobalFlow(99)));
                  },
                  &cb_args));

  // Emit again when cat2 is disabled so disabled_cb_called stays false.
  PERFETTO_TE(cat2, PERFETTO_TE_INSTANT("still_disabled"),
              PERFETTO_TE_EVENT_CALLBACK(
                  [](struct PerfettoTeHlEventContext*, void* arg) {
                    *static_cast<bool*>(arg) = true;
                  },
                  &disabled_cb_called));
  EXPECT_FALSE(disabled_cb_called);

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();
  auto dbg_names = InternedStrings(
      data, perfetto_protos_InternedData_debug_annotation_names_field_number);
  std::map<uint64_t, std::string> name_by_iid;
  for (const auto& [iid, name] : dbg_names) {
    name_by_iid[iid] = name;
  }

  std::vector<std::pair<std::string, std::string>> str_args;
  bool saw_bool = false;
  uint64_t uint_val = 0;
  int64_t int_val = 0;
  double double_val = 0;
  uint64_t ptr_val = 0;
  std::vector<uint64_t> flow_ids;

  for (auto packet :
       IdFieldView(data, perfetto_protos_Trace_packet_field_number)) {
    for (auto te : IdFieldView(
             packet, perfetto_protos_TracePacket_track_event_field_number)) {
      for (auto flow :
           IdFieldView(te, perfetto_protos_TrackEvent_flow_ids_field_number)) {
        flow_ids.push_back(flow.value.integer64);
      }
      for (auto dbg : IdFieldView(
               te, perfetto_protos_TrackEvent_debug_annotations_field_number)) {
        IdFieldView iid_f(
            dbg, perfetto_protos_DebugAnnotation_name_iid_field_number);
        ASSERT_THAT(iid_f, ElementsAre(VarIntField(_)));
        const std::string& arg_name =
            name_by_iid[iid_f.front().value.integer64];
        if (arg_name == "direct" || arg_name == "s1" || arg_name == "s2") {
          IdFieldView sv(
              dbg, perfetto_protos_DebugAnnotation_string_value_field_number);
          ASSERT_THAT(sv, ElementsAre(StringField(_)));
          str_args.emplace_back(
              arg_name, std::string(reinterpret_cast<const char*>(
                                        sv.front().value.delimited.start),
                                    sv.front().value.delimited.len));
        } else if (arg_name == "b") {
          saw_bool =
              IdFieldView(
                  dbg, perfetto_protos_DebugAnnotation_bool_value_field_number)
                  .front()
                  .value.integer64 != 0;
        } else if (arg_name == "u") {
          uint_val =
              IdFieldView(
                  dbg, perfetto_protos_DebugAnnotation_uint_value_field_number)
                  .front()
                  .value.integer64;
        } else if (arg_name == "i") {
          int_val = static_cast<int64_t>(
              IdFieldView(
                  dbg, perfetto_protos_DebugAnnotation_int_value_field_number)
                  .front()
                  .value.integer64);
        } else if (arg_name == "d") {
          double_val =
              IdFieldView(
                  dbg,
                  perfetto_protos_DebugAnnotation_double_value_field_number)
                  .front()
                  .value.double_val;
        } else if (arg_name == "p") {
          ptr_val =
              IdFieldView(
                  dbg,
                  perfetto_protos_DebugAnnotation_pointer_value_field_number)
                  .front()
                  .value.integer64;
        }
      }
    }
  }

  EXPECT_THAT(str_args, ElementsAre(testing::Pair("direct", "prefix"),
                                    testing::Pair("s1", "dyn-1"),
                                    testing::Pair("s2", "dyn-2")));
  EXPECT_TRUE(saw_bool);
  EXPECT_EQ(uint_val, 42u);
  EXPECT_EQ(int_val, -7);
  EXPECT_DOUBLE_EQ(double_val, 1.5);
  EXPECT_EQ(ptr_val, reinterpret_cast<uintptr_t>(&cb_args.ptr_target));
  EXPECT_THAT(flow_ids, ElementsAre(99u));
}

TEST_F(SharedLibTrackEventTest, TrackEventHlStaticName) {
  TracingSession tracing_session = TracingSession::Builder()
                                       .set_data_source_name("track_event")
                                       .add_enabled_category("*")
                                       .Build();

  static constexpr char kStaticName[] = "static_event";
  // Emit the static name twice, mix in a content-interned name, clear
  // incremental state, emit it again, then check PERFETTO_TE_NO_INTERN().
  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT(kStaticName),
              PERFETTO_TE_STATIC_NAME());
  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT(kStaticName),
              PERFETTO_TE_STATIC_NAME());
  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("dynamic_event"));

  perfetto::test::TracingMuxerImplInternalsForTest::ClearIncrementalState();
  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT(kStaticName),
              PERFETTO_TE_STATIC_NAME());
  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT(kStaticName), PERFETTO_TE_STATIC_NAME(),
              PERFETTO_TE_NO_INTERN());

  tracing_session.StopBlocking();
  std::vector<uint8_t> data = tracing_session.ReadBlocking();

  auto event_names = InternedStrings(
      data, perfetto_protos_InternedData_event_names_field_number);
  size_t static_intern_defs = 0;
  uint64_t dynamic_iid = 0;
  std::vector<uint64_t> static_def_iids;
  for (const auto& [iid, name] : event_names) {
    if (name == kStaticName) {
      ++static_intern_defs;
      static_def_iids.push_back(iid);
    } else if (name == "dynamic_event") {
      dynamic_iid = iid;
    }
  }
  // Defined once before ClearIncrementalState and once after.
  EXPECT_EQ(static_intern_defs, 2u);
  ASSERT_NE(dynamic_iid, 0u);
  for (uint64_t iid : static_def_iids) {
    EXPECT_NE(iid, dynamic_iid);
  }

  std::vector<uint64_t> name_iids =
      EventFieldValues(data, perfetto_protos_TrackEvent_name_iid_field_number);
  // Three interned static-name events + one dynamic-name event.
  ASSERT_EQ(name_iids.size(), 4u);
  EXPECT_EQ(name_iids[0], name_iids[1]);
  EXPECT_EQ(name_iids[2], dynamic_iid);

  // The last event has PERFETTO_TE_NO_INTERN(), so its name is inline.
  std::vector<std::string> inline_names;
  for (auto packet :
       IdFieldView(data, perfetto_protos_Trace_packet_field_number)) {
    for (auto te : IdFieldView(
             packet, perfetto_protos_TracePacket_track_event_field_number)) {
      for (auto nf :
           IdFieldView(te, perfetto_protos_TrackEvent_name_field_number)) {
        inline_names.emplace_back(
            reinterpret_cast<const char*>(nf.value.delimited.start),
            nf.value.delimited.len);
      }
    }
  }
  EXPECT_THAT(inline_names, ElementsAre(kStaticName));
}

TEST_F(SharedLibTrackEventTest, RecoverIncrementalStateAfterSmbDrop) {
  struct BlockerState {
    WaitableEvent on_flush_started;
    WaitableEvent on_flush_unblocked;
    std::atomic<bool> block_first{true};
  };

  static BlockerState* active_blocker = nullptr;
  static bool registered = [] {
    static struct PerfettoDs blocker = PERFETTO_DS_INIT();
    struct PerfettoDsParams ds_params = PerfettoDsParamsDefault();
    ds_params.on_flush_cb = [](struct PerfettoDsImpl*, PerfettoDsInstanceIndex,
                               void*, void*, struct PerfettoDsOnFlushArgs*) {
      if (active_blocker && active_blocker->block_first.exchange(false)) {
        active_blocker->on_flush_started.Notify();
        active_blocker->on_flush_unblocked.WaitForNotification();
      }
    };
    return PerfettoDsRegister(&blocker, "com.example.drop_blocker", ds_params);
  }();
  ASSERT_TRUE(registered);

  BlockerState blocker_state;
  active_blocker = &blocker_state;
  struct ResetGuard {
    ~ResetGuard() { active_blocker = nullptr; }
  } guard;

  // Build a config without incremental_state_config so recovery relies solely
  // on TraceWriter drop_count detection, and enable both track_event and the
  // blocker data source.
  struct PerfettoPbMsgWriter writer;
  struct PerfettoHeapBuffer* hb = PerfettoHeapBufferCreate(&writer);
  struct perfetto_protos_TraceConfig cfg;
  PerfettoPbMsgInit(&cfg.msg, &writer);
  {
    struct perfetto_protos_TraceConfig_BufferConfig buf;
    perfetto_protos_TraceConfig_begin_buffers(&cfg, &buf);
    perfetto_protos_TraceConfig_BufferConfig_set_size_kb(&buf, 1024);
    perfetto_protos_TraceConfig_end_buffers(&cfg, &buf);
  }
  {
    struct perfetto_protos_TraceConfig_DataSource ds;
    struct perfetto_protos_DataSourceConfig ds_cfg;
    struct perfetto_protos_TrackEventConfig te_cfg;
    perfetto_protos_TraceConfig_begin_data_sources(&cfg, &ds);
    perfetto_protos_TraceConfig_DataSource_begin_config(&ds, &ds_cfg);
    perfetto_protos_DataSourceConfig_set_cstr_name(&ds_cfg, "track_event");
    perfetto_protos_DataSourceConfig_begin_track_event_config(&ds_cfg, &te_cfg);
    perfetto_protos_TrackEventConfig_set_cstr_enabled_categories(&te_cfg, "*");
    perfetto_protos_DataSourceConfig_end_track_event_config(&ds_cfg, &te_cfg);
    perfetto_protos_TraceConfig_DataSource_end_config(&ds, &ds_cfg);
    perfetto_protos_TraceConfig_end_data_sources(&cfg, &ds);
  }
  {
    struct perfetto_protos_TraceConfig_DataSource ds;
    struct perfetto_protos_DataSourceConfig ds_cfg;
    perfetto_protos_TraceConfig_begin_data_sources(&cfg, &ds);
    perfetto_protos_TraceConfig_DataSource_begin_config(&ds, &ds_cfg);
    perfetto_protos_DataSourceConfig_set_cstr_name(&ds_cfg,
                                                   "com.example.drop_blocker");
    perfetto_protos_TraceConfig_DataSource_end_config(&ds, &ds_cfg);
    perfetto_protos_TraceConfig_end_data_sources(&cfg, &ds);
  }
  PerfettoPbMsgFinalize(&cfg.msg);
  size_t cfg_size = PerfettoPbMsgWriterGetWrittenSize(&writer);
  std::vector<uint8_t> cfg_buf(cfg_size);
  PerfettoHeapBufferCopyInto(hb, &writer, cfg_buf.data(), cfg_size);
  PerfettoHeapBufferDestroy(hb, &writer);

  struct PerfettoTracingSessionImpl* ts =
      PerfettoTracingSessionCreate(PERFETTO_BACKEND_IN_PROCESS);
  ASSERT_NE(ts, nullptr);
  ASSERT_TRUE(PerfettoTracingSessionSetup(ts, cfg_buf.data(), cfg_size, -1));
  PerfettoTracingSessionStartBlocking(ts);
  TracingSession session = TracingSession::Adopt(ts);

  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("before_drop"));

  // Block the service thread inside OnFlush so SMB chunks cannot drain while
  // we flood track events until the writer enters drop mode.
  PerfettoTracingSessionFlushAsync(ts, 0, nullptr, nullptr);
  blocker_state.on_flush_started.WaitForNotification();

  std::string large_str(1024, 'x');
  for (int i = 0; i < 2048; i++) {
    PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("flood"),
                PERFETTO_TE_ARG_STRING("payload", large_str.c_str()));
  }

  blocker_state.on_flush_unblocked.Notify();
  ASSERT_TRUE(session.FlushBlocking(5000));

  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("before_drop"));
  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("after_drop"));

  session.StopBlocking();
  std::vector<uint8_t> data = session.ReadBlocking();

  bool saw_dropped = false;
  bool saw_clear_after_drop = false;
  std::vector<std::string> names_after_clear;
  std::vector<uint64_t> event_iids_after_clear;
  std::map<uint64_t, std::string> name_by_iid_after_clear;

  for (auto packet :
       IdFieldView(data, perfetto_protos_Trace_packet_field_number)) {
    IdFieldView dropped(
        packet,
        perfetto_protos_TracePacket_previous_packet_dropped_field_number);
    if (dropped.size() > 0 && dropped.front().value.integer64 != 0) {
      saw_dropped = true;
    }
    IdFieldView seq_flags(
        packet, perfetto_protos_TracePacket_sequence_flags_field_number);
    if (saw_dropped && seq_flags.size() > 0 &&
        (seq_flags.front().value.integer64 &
         perfetto_protos_TracePacket_SEQ_INCREMENTAL_STATE_CLEARED) != 0) {
      saw_clear_after_drop = true;
      names_after_clear.clear();
      event_iids_after_clear.clear();
      name_by_iid_after_clear.clear();
    }
    if (!saw_clear_after_drop) {
      continue;
    }
    for (auto interned : IdFieldView(
             packet, perfetto_protos_TracePacket_interned_data_field_number)) {
      for (auto entry :
           IdFieldView(interned,
                       perfetto_protos_InternedData_event_names_field_number)) {
        IdFieldView iid_f(entry, perfetto_protos_EventName_iid_field_number);
        IdFieldView name_f(entry, perfetto_protos_EventName_name_field_number);
        if (iid_f.size() == 1 && name_f.size() == 1) {
          std::string s(reinterpret_cast<const char*>(
                            name_f.front().value.delimited.start),
                        name_f.front().value.delimited.len);
          names_after_clear.push_back(s);
          name_by_iid_after_clear[iid_f.front().value.integer64] = s;
        }
      }
    }
    for (auto te : IdFieldView(
             packet, perfetto_protos_TracePacket_track_event_field_number)) {
      for (auto iid_f :
           IdFieldView(te, perfetto_protos_TrackEvent_name_iid_field_number)) {
        event_iids_after_clear.push_back(iid_f.value.integer64);
      }
    }
  }

  EXPECT_TRUE(saw_dropped);
  EXPECT_TRUE(saw_clear_after_drop);
  EXPECT_THAT(names_after_clear, testing::Contains("before_drop"));
  EXPECT_THAT(names_after_clear, testing::Contains("after_drop"));

  std::vector<std::string> resolved_names;
  for (uint64_t iid : event_iids_after_clear) {
    auto it = name_by_iid_after_clear.find(iid);
    if (it != name_by_iid_after_clear.end()) {
      resolved_names.push_back(it->second);
    }
  }
  EXPECT_THAT(resolved_names,
              testing::IsSupersetOf({"before_drop", "after_drop"}));
}

TEST_F(SharedLibTrackEventTest, TracingSessionSetupWithFd) {
  auto tmp = perfetto::base::TempFile::Create();
  ASSERT_TRUE(tmp.ok()) << tmp.status().message();
  std::vector<uint8_t> cfg = TracingSession::Builder()
                                 .set_data_source_name("track_event")
                                 .add_enabled_category("*")
                                 .BuildProtoConfig();

  struct PerfettoTracingSessionImpl* ts =
      PerfettoTracingSessionCreate(PERFETTO_BACKEND_IN_PROCESS);
  ASSERT_NE(ts, nullptr);

  EXPECT_FALSE(PerfettoTracingSessionSetup(ts, nullptr, 1, -1));

  // Malformed protobuf bytes fail Setup synchronously.
  const uint8_t bad_cfg[] = {0xFF, 0xFF, 0xFF};
  EXPECT_FALSE(PerfettoTracingSessionSetup(ts, bad_cfg, sizeof(bad_cfg), -1));

  ASSERT_TRUE(
      PerfettoTracingSessionSetup(ts, cfg.data(), cfg.size(), tmp->fd()));
  PerfettoTracingSessionStartBlocking(ts);

  TracingSession session = TracingSession::Adopt(ts);
  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("fd_event"));
  session.StopBlocking();
  session.WaitForStopped();

  std::string raw;
  ASSERT_TRUE(perfetto::base::ReadFile(tmp->path(), &raw));
  std::vector<uint8_t> data(raw.begin(), raw.end());
  EXPECT_THAT(InternedStrings(
                  data, perfetto_protos_InternedData_event_names_field_number),
              testing::Contains(testing::Pair(_, "fd_event")));
}

TEST_F(SharedLibTrackEventTest, TraceConfigArgsBuilder) {
  auto serialize = [](const struct PerfettoTraceConfigArgs& args) {
    struct PerfettoPbMsgWriter writer;
    struct PerfettoHeapBuffer* hb = PerfettoHeapBufferCreate(&writer);
    struct perfetto_protos_TraceConfig cfg;
    PerfettoPbMsgInit(&cfg.msg, &writer);
    PerfettoTraceConfigWrite(&cfg, &args);
    PerfettoPbMsgFinalize(&cfg.msg);
    size_t sz = PerfettoPbMsgWriterGetWrittenSize(&writer);
    std::vector<uint8_t> out(sz);
    PerfettoHeapBufferCopyInto(hb, &writer, out.data(), sz);
    PerfettoHeapBufferDestroy(hb, &writer);
    return out;
  };

  // Ring-buffer default sets incremental_state_config.clear_period_ms to 5000.
  {
    struct PerfettoTraceConfigArgs args = PERFETTO_TRACE_CONFIG_ARGS_INIT();
    args.buffer_size_kb = 1024;
    std::vector<uint8_t> buf = serialize(args);
    EXPECT_THAT(
        FieldView(buf),
        testing::Contains(PbField(
            perfetto_protos_TraceConfig_incremental_state_config_field_number,
            MsgField(testing::ElementsAre(PbField(
                perfetto_protos_TraceConfig_IncrementalStateConfig_clear_period_ms_field_number,
                VarIntField(
                    PERFETTO_TRACE_CONFIG_DEFAULT_INCREMENTAL_STATE_CLEAR_PERIOD_MS)))))));
  }

  // DISCARD fill policy and explicit 0 omit incremental_state_config.
  for (uint32_t policy :
       {static_cast<uint32_t>(perfetto_protos_TraceConfig_BufferConfig_DISCARD),
        static_cast<uint32_t>(
            perfetto_protos_TraceConfig_BufferConfig_RING_BUFFER)}) {
    struct PerfettoTraceConfigArgs args = PERFETTO_TRACE_CONFIG_ARGS_INIT();
    args.buffer_size_kb = 1024;
    args.buffer_fill_policy = policy;
    if (policy == perfetto_protos_TraceConfig_BufferConfig_RING_BUFFER) {
      args.incremental_state_clear_period_ms = 0;
    }
    std::vector<uint8_t> buf = serialize(args);
    EXPECT_THAT(
        FieldView(buf),
        testing::Not(testing::Contains(PbField(
            perfetto_protos_TraceConfig_incremental_state_config_field_number,
            _))));
  }

  // End-to-end session configured with PerfettoTracingSessionSetupWithArgs().
  const char* enabled[] = {"cat1", nullptr};
  const char* disabled[] = {"*", nullptr};
  struct PerfettoTraceConfigArgs args = PERFETTO_TRACE_CONFIG_ARGS_INIT();
  args.buffer_size_kb = 1024;
  args.enable_track_event = true;
  args.enabled_categories = enabled;
  args.disabled_categories = disabled;

  struct PerfettoTracingSessionImpl* ts =
      PerfettoTracingSessionCreate(PERFETTO_BACKEND_IN_PROCESS);
  ASSERT_NE(ts, nullptr);
  ASSERT_TRUE(PerfettoTracingSessionSetupWithArgs(ts, &args, -1));
  PerfettoTracingSessionStartBlocking(ts);
  TracingSession session = TracingSession::Adopt(ts);

  PERFETTO_TE(cat1, PERFETTO_TE_INSTANT("kept_event"));
  PERFETTO_TE(cat2, PERFETTO_TE_INSTANT("dropped_event"));

  session.StopBlocking();
  std::vector<uint8_t> data = session.ReadBlocking();
  auto names = InternedStrings(
      data, perfetto_protos_InternedData_event_names_field_number);
  EXPECT_THAT(names, testing::Contains(testing::Pair(_, "kept_event")));
  EXPECT_THAT(names, testing::Not(
                         testing::Contains(testing::Pair(_, "dropped_event"))));
}

}  // namespace
