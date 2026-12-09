/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include "src/android_sdk/jni/dev_perfetto_sdk_PerfettoTrackEventExtra.h"

#include <jni.h>
#include "src/android_sdk/jni/macros.h"
#include "src/android_sdk/jni/register_natives.h"
#include "src/android_sdk/nativehelper/JNIHelp.h"
#include "src/android_sdk/nativehelper/scoped_utf_chars.h"
#include "src/android_sdk/perfetto_sdk_for_jni/tracing_sdk.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace perfetto {
namespace jni {

template <typename T>
inline static T* toPointer(jlong ptr) {
  return reinterpret_cast<T*>(static_cast<uintptr_t>(ptr));
}

template <typename T>
inline static jlong toJLong(T* ptr) {
  return static_cast<jlong>(reinterpret_cast<uintptr_t>(ptr));
}

// Converts UTF-16 code units into ASCII bytes, replacing code units > 0xFF
// with '?'. Simple indexed loop allows NEON/SSE auto-vectorization.
inline void CopyUtf16ToAscii(const jchar* src, size_t len, char* dst) {
  for (size_t i = 0; i < len; ++i) {
    const jchar c = src[i];
    dst[i] = (c <= 0xFF) ? static_cast<char>(c) : '?';
  }
}

// Converts |val| directly into |*out| without intermediate TLS buffering or
// strlen() calls. Reuses |out|'s existing capacity.
static void Utf16ToAsciiInto(JNIEnv* env, jstring val, std::string* out) {
  if (!val) {
    out->clear();
    return;
  }
  const jsize jlen = env->GetStringLength(val);
  if (jlen <= 0) {
    out->clear();
    return;
  }
  const auto len = static_cast<size_t>(jlen);
  out->resize(len);
  constexpr size_t kStackChars = 128;
  if (len <= kStackChars) {
    PERFETTO_JNI_NO_AUTO_INIT jchar jchar_buf[kStackChars];
    env->GetStringRegion(val, 0, jlen, jchar_buf);
    CopyUtf16ToAscii(jchar_buf, len, out->data());
  } else {
    const jchar* chars = env->GetStringCritical(val, nullptr);
    CopyUtf16ToAscii(chars, len, out->data());
    env->ReleaseStringCritical(val, chars);
  }
}

static std::string Utf16ToAscii(JNIEnv* env, jstring val) {
  std::string out;
  Utf16ToAsciiInto(env, val, &out);
  return out;
}

// Converts |val| into |stack_buf| if it fits (with NUL terminator), otherwise
// into |*heap_buf|. Returns a NUL-terminated pointer valid for the lifetime of
// |stack_buf| and |*heap_buf|.
static const char* Utf16ToAsciiCstr(JNIEnv* env,
                                    jstring val,
                                    char* stack_buf,
                                    size_t stack_buf_size,
                                    std::string* heap_buf) {
  if (!val) {
    return "";
  }
  const jsize jlen = env->GetStringLength(val);
  if (jlen <= 0) {
    return "";
  }
  const auto len = static_cast<size_t>(jlen);
  if (len < stack_buf_size) {
    PERFETTO_JNI_NO_AUTO_INIT jchar jchar_buf[256];
    if (len <= sizeof(jchar_buf) / sizeof(jchar_buf[0])) {
      env->GetStringRegion(val, 0, jlen, jchar_buf);
      CopyUtf16ToAscii(jchar_buf, len, stack_buf);
    } else {
      const jchar* chars = env->GetStringCritical(val, nullptr);
      CopyUtf16ToAscii(chars, len, stack_buf);
      env->ReleaseStringCritical(val, chars);
    }
    stack_buf[len] = '\0';
    return stack_buf;
  }
  heap_buf->resize(len);
  const jchar* chars = env->GetStringCritical(val, nullptr);
  CopyUtf16ToAscii(chars, len, heap_buf->data());
  env->ReleaseStringCritical(val, chars);
  return heap_buf->c_str();
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraArg_init(JNIEnv* env,
                                                              jclass,
                                                              jstring name) {
  return toJLong(new sdk_for_jni::DebugArg(Utf16ToAscii(env, name)));
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraArg_delete(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(&sdk_for_jni::DebugArg::delete_arg);
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraArg_get_extra_ptr(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr) {
  sdk_for_jni::DebugArg* arg = toPointer<sdk_for_jni::DebugArg>(ptr);
  return toJLong(arg->get());
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraArg_set_value_int64(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr,
    jlong val) {
  sdk_for_jni::DebugArg* arg = toPointer<sdk_for_jni::DebugArg>(ptr);
  auto& arg_int64 = arg->get()->arg_int64;
  arg_int64.header.type = PERFETTO_TE_HL_EXTRA_TYPE_DEBUG_ARG_INT64;
  arg_int64.name = arg->name();
  arg_int64.value = val;
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraArg_set_value_bool(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr,
    jboolean val) {
  sdk_for_jni::DebugArg* arg = toPointer<sdk_for_jni::DebugArg>(ptr);
  auto& arg_bool = arg->get()->arg_bool;
  arg_bool.header.type = PERFETTO_TE_HL_EXTRA_TYPE_DEBUG_ARG_BOOL;
  arg_bool.name = arg->name();
  arg_bool.value = val;
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraArg_set_value_double(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr,
    jdouble val) {
  sdk_for_jni::DebugArg* arg = toPointer<sdk_for_jni::DebugArg>(ptr);
  auto& arg_double = arg->get()->arg_double;
  arg_double.header.type = PERFETTO_TE_HL_EXTRA_TYPE_DEBUG_ARG_DOUBLE;
  arg_double.name = arg->name();
  arg_double.value = val;
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraArg_set_value_string(
    JNIEnv* env,
    jclass,
    jlong ptr,
    jstring val) {
  sdk_for_jni::DebugArg* arg = toPointer<sdk_for_jni::DebugArg>(ptr);
  auto& arg_string = arg->get()->arg_string;
  arg_string.header.type = PERFETTO_TE_HL_EXTRA_TYPE_DEBUG_ARG_STRING;
  arg_string.name = arg->name();
  Utf16ToAsciiInto(env, val, arg->mutable_value());
  arg_string.value = arg->mutable_value()->c_str();
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraField_init(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(new sdk_for_jni::ProtoField());
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraFieldNested_init(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(new sdk_for_jni::ProtoFieldNested());
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraField_delete(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(&sdk_for_jni::ProtoField::delete_field);
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraFieldNested_delete(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(&sdk_for_jni::ProtoFieldNested::delete_field);
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraField_get_extra_ptr(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr) {
  sdk_for_jni::ProtoField* field = toPointer<sdk_for_jni::ProtoField>(ptr);
  return toJLong(field->get());
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraFieldNested_get_extra_ptr(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr) {
  sdk_for_jni::ProtoFieldNested* field =
      toPointer<sdk_for_jni::ProtoFieldNested>(ptr);
  return toJLong(field->get());
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraField_set_value_int64(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr,
    jlong id,
    jlong val) {
  sdk_for_jni::ProtoField* field = toPointer<sdk_for_jni::ProtoField>(ptr);
  auto& field_varint = field->get()->field_varint;
  field_varint.header.type = PERFETTO_TE_HL_PROTO_TYPE_VARINT;
  field_varint.header.id = static_cast<uint32_t>(id);
  field_varint.value = val;
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraField_set_value_double(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr,
    jlong id,
    jdouble val) {
  sdk_for_jni::ProtoField* field = toPointer<sdk_for_jni::ProtoField>(ptr);
  auto& field_double = field->get()->field_double;
  field_double.header.type = PERFETTO_TE_HL_PROTO_TYPE_DOUBLE;
  field_double.header.id = static_cast<uint32_t>(id);
  field_double.value = val;
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraField_set_value_string(
    JNIEnv* env,
    jclass,
    jlong ptr,
    jlong id,
    jstring val) {
  sdk_for_jni::ProtoField* field = toPointer<sdk_for_jni::ProtoField>(ptr);
  auto& field_cstr = field->get()->field_cstr;
  field_cstr.header.type = PERFETTO_TE_HL_PROTO_TYPE_CSTR;
  field_cstr.header.id = static_cast<uint32_t>(id);
  Utf16ToAsciiInto(env, val, field->mutable_str());
  field_cstr.str = field->mutable_str()->c_str();
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraField_set_value_bytes(
    JNIEnv* env,
    jclass,
    jlong ptr,
    jlong id,
    jbyteArray val) {
  sdk_for_jni::ProtoField* field = toPointer<sdk_for_jni::ProtoField>(ptr);
  const jsize len = val ? env->GetArrayLength(val) : 0;
  uint8_t* dst =
      field->set_bytes(static_cast<uint32_t>(id), static_cast<size_t>(len));
  if (dst) {
    env->GetByteArrayRegion(val, 0, len, reinterpret_cast<jbyte*>(dst));
  }
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraField_release_bytes(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr) {
  sdk_for_jni::ProtoField* field = toPointer<sdk_for_jni::ProtoField>(ptr);
  field->release_bytes();
}

static void
dev_perfetto_sdk_PerfettoTrackEventExtraField_set_value_with_interning(
    JNIEnv* env,
    jclass,
    jlong ptr,
    jlong id,
    jstring val,
    jlong interned_type_id) {
  sdk_for_jni::ProtoField* field = toPointer<sdk_for_jni::ProtoField>(ptr);
  auto& field_cstr = field->get()->field_cstr_interned;
  field_cstr.header.type = PERFETTO_TE_HL_PROTO_TYPE_CSTR_INTERNED;
  field_cstr.header.id = static_cast<uint32_t>(id);
  Utf16ToAsciiInto(env, val, field->mutable_str());
  field_cstr.str = field->mutable_str()->c_str();
  field_cstr.interned_type_id = static_cast<uint32_t>(interned_type_id);
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraFieldNested_add_field(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong field_ptr,
    jlong arg_ptr) {
  sdk_for_jni::ProtoFieldNested* field =
      toPointer<sdk_for_jni::ProtoFieldNested>(field_ptr);
  field->add_field(toPointer<PerfettoTeHlProtoField>(arg_ptr));
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraFieldNested_set_id(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr,
    jlong id) {
  sdk_for_jni::ProtoFieldNested* field =
      toPointer<sdk_for_jni::ProtoFieldNested>(ptr);
  field->set_id(id);
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraFlow_init(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(new sdk_for_jni::Flow());
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraFlow_set_process_flow(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr,
    jlong id) {
  sdk_for_jni::Flow* flow = toPointer<sdk_for_jni::Flow>(ptr);
  flow->set_process_flow(id);
}

static void
dev_perfetto_sdk_PerfettoTrackEventExtraFlow_set_process_terminating_flow(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr,
    jlong id) {
  sdk_for_jni::Flow* flow = toPointer<sdk_for_jni::Flow>(ptr);
  flow->set_process_terminating_flow(id);
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraFlow_delete(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(&sdk_for_jni::Flow::delete_flow);
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraFlow_get_extra_ptr(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr) {
  sdk_for_jni::Flow* flow = toPointer<sdk_for_jni::Flow>(ptr);
  return toJLong(flow->get());
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraNamedTrack_init(
    JNIEnv* env,
    jclass,
    jlong id,
    jstring name,
    jlong parent_uuid,
    jboolean is_name_static) {
  return toJLong(new sdk_for_jni::NamedTrack(
      id, parent_uuid, Utf16ToAscii(env, name), is_name_static));
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraNamedTrack_delete(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(&sdk_for_jni::NamedTrack::delete_track);
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraNamedTrack_get_extra_ptr(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr) {
  sdk_for_jni::NamedTrack* track = toPointer<sdk_for_jni::NamedTrack>(ptr);
  return toJLong(track->get());
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraNestedTracks_init(
    JNIEnv* env,
    jclass,
    jint root_type,
    jobjectArray names,
    jlongArray ids,
    jintArray sibling_order_ranks,
    jintArray child_orderings,
    jintArray sibling_merge_behaviors,
    jobjectArray merge_keys_str,
    jlongArray merge_keys_int) {
  const jsize num_names = env->GetArrayLength(names);
  // All the arrays are built in lockstep by PerfettoTrack, so the lengths
  // should match. Tracing must never crash the caller, so on a mismatch just
  // log and use the shortest length rather than over-reading.
  jsize n = num_names;
  const jsize lengths[] = {env->GetArrayLength(ids),
                           env->GetArrayLength(sibling_order_ranks),
                           env->GetArrayLength(child_orderings),
                           env->GetArrayLength(sibling_merge_behaviors),
                           env->GetArrayLength(merge_keys_str),
                           env->GetArrayLength(merge_keys_int)};
  for (jsize length : lengths) {
    if (length != num_names) {
      __android_log_print(ANDROID_LOG_ERROR, "PerfettoJNI",
                          "nested track parallel array length mismatch "
                          "(names %d vs %d)",
                          num_names, length);
      n = n < length ? n : length;
    }
  }
  // Bulk-copy the primitive arrays, then assemble one NestedLevel per level.
  // The name and merge key (object arrays) have no region accessor, so they are
  // read per element.
  std::vector<uint64_t> ids_vec(static_cast<size_t>(n));
  env->GetLongArrayRegion(ids, 0, n, reinterpret_cast<jlong*>(ids_vec.data()));
  std::vector<int32_t> ranks_vec(static_cast<size_t>(n));
  env->GetIntArrayRegion(sibling_order_ranks, 0, n,
                         reinterpret_cast<jint*>(ranks_vec.data()));
  std::vector<uint32_t> orderings_vec(static_cast<size_t>(n));
  env->GetIntArrayRegion(child_orderings, 0, n,
                         reinterpret_cast<jint*>(orderings_vec.data()));
  std::vector<uint32_t> merge_behaviors_vec(static_cast<size_t>(n));
  env->GetIntArrayRegion(sibling_merge_behaviors, 0, n,
                         reinterpret_cast<jint*>(merge_behaviors_vec.data()));
  std::vector<uint64_t> merge_keys_int_vec(static_cast<size_t>(n));
  env->GetLongArrayRegion(merge_keys_int, 0, n,
                          reinterpret_cast<jlong*>(merge_keys_int_vec.data()));

  std::vector<sdk_for_jni::NestedLevel> levels(static_cast<size_t>(n));
  for (jsize i = 0; i < n; i++) {
    sdk_for_jni::NestedLevel& level = levels[static_cast<size_t>(i)];
    jstring s = static_cast<jstring>(env->GetObjectArrayElement(names, i));
    Utf16ToAsciiInto(env, s, &level.name);
    env->DeleteLocalRef(s);
    level.id = ids_vec[static_cast<size_t>(i)];
    level.sibling_order_rank = ranks_vec[static_cast<size_t>(i)];
    level.child_ordering = orderings_vec[static_cast<size_t>(i)];
    level.sibling_merge_behavior = merge_behaviors_vec[static_cast<size_t>(i)];
    jstring key =
        static_cast<jstring>(env->GetObjectArrayElement(merge_keys_str, i));
    if (key == nullptr) {
      level.sibling_merge_key_str = std::nullopt;
    } else {
      level.sibling_merge_key_str = Utf16ToAscii(env, key);
      env->DeleteLocalRef(key);
    }
    level.sibling_merge_key_int = merge_keys_int_vec[static_cast<size_t>(i)];
  }
  return toJLong(new sdk_for_jni::NestedTracks(
      static_cast<sdk_for_jni::RootType>(root_type), std::move(levels)));
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraNestedTracks_delete(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(&sdk_for_jni::NestedTracks::delete_track);
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraNestedTracks_get_extra_ptr(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr) {
  sdk_for_jni::NestedTracks* track = toPointer<sdk_for_jni::NestedTracks>(ptr);
  return toJLong(track->get());
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraCounterTrack_init(
    JNIEnv* env,
    jclass,
    jstring name,
    jlong parent_uuid,
    jboolean is_name_static) {
  return toJLong(new sdk_for_jni::RegisteredTrack(
      // id disambiguates same-named named-tracks; unused for counter/state.
      /*id=*/0, parent_uuid, Utf16ToAscii(env, name),
      /*is_counter=*/true, is_name_static, /*is_state=*/false));
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraCounterTrack_delete(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(&sdk_for_jni::RegisteredTrack::delete_track);
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraCounterTrack_get_extra_ptr(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr) {
  sdk_for_jni::RegisteredTrack* track =
      toPointer<sdk_for_jni::RegisteredTrack>(ptr);
  return toJLong(track->get());
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraStateTrack_init(
    JNIEnv* env,
    jclass,
    jstring name,
    jlong parent_uuid,
    jboolean is_name_static) {
  return toJLong(new sdk_for_jni::RegisteredTrack(
      // id disambiguates same-named named-tracks; unused for counter/state.
      /*id=*/0, parent_uuid, Utf16ToAscii(env, name),
      /*is_counter=*/false, is_name_static, /*is_state=*/true));
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraStateTrack_delete(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(&sdk_for_jni::RegisteredTrack::delete_track);
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraStateTrack_get_extra_ptr(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr) {
  sdk_for_jni::RegisteredTrack* track =
      toPointer<sdk_for_jni::RegisteredTrack>(ptr);
  return toJLong(track->get());
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraCorrelationId_init(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(new sdk_for_jni::CorrelationId());
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraCorrelationId_delete(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(&sdk_for_jni::CorrelationId::delete_correlation_id);
}

static jlong
dev_perfetto_sdk_PerfettoTrackEventExtraCorrelationId_get_extra_ptr(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr) {
  sdk_for_jni::CorrelationId* correlation_id =
      toPointer<sdk_for_jni::CorrelationId>(ptr);
  return toJLong(correlation_id->get());
}

static void
dev_perfetto_sdk_PerfettoTrackEventExtraCorrelationId_set_value_int64(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr,
    jlong val) {
  sdk_for_jni::CorrelationId* correlation_id =
      toPointer<sdk_for_jni::CorrelationId>(ptr);
  auto& id = correlation_id->get()->correlation_id;
  id.header.type = PERFETTO_TE_HL_EXTRA_TYPE_CORRELATION_ID;
  id.id = static_cast<uint64_t>(val);
}

static void
dev_perfetto_sdk_PerfettoTrackEventExtraCorrelationId_set_value_string(
    JNIEnv* env,
    jclass,
    jlong ptr,
    jstring val) {
  sdk_for_jni::CorrelationId* correlation_id =
      toPointer<sdk_for_jni::CorrelationId>(ptr);
  auto& id_str = correlation_id->get()->correlation_id_str;
  id_str.header.type = PERFETTO_TE_HL_EXTRA_TYPE_CORRELATION_ID_STR;
  Utf16ToAsciiInto(env, val, correlation_id->mutable_str());
  id_str.str = correlation_id->mutable_str()->c_str();
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraCounter_init(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(new sdk_for_jni::Counter());
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraCounter_delete(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(&sdk_for_jni::Counter::delete_counter);
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraCounter_get_extra_ptr(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr) {
  sdk_for_jni::Counter* counter = toPointer<sdk_for_jni::Counter>(ptr);
  return toJLong(counter->get());
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraCounter_set_value_int64(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr,
    jlong val) {
  sdk_for_jni::Counter* counter = toPointer<sdk_for_jni::Counter>(ptr);
  auto& counter_int64 = counter->get()->counter_int64;
  counter_int64.header.type = PERFETTO_TE_HL_EXTRA_TYPE_COUNTER_INT64;
  counter_int64.value = val;
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraCounter_set_value_double(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr,
    jdouble val) {
  sdk_for_jni::Counter* counter = toPointer<sdk_for_jni::Counter>(ptr);
  auto& counter_double = counter->get()->counter_double;
  counter_double.header.type = PERFETTO_TE_HL_EXTRA_TYPE_COUNTER_DOUBLE;
  counter_double.value = val;
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtra_init(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(new sdk_for_jni::Extra());
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtra_delete(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(&sdk_for_jni::Extra::delete_extra);
}

static void dev_perfetto_sdk_PerfettoTrackEventExtra_add_arg(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong extra_ptr,
    jlong arg_ptr) {
  sdk_for_jni::Extra* extra = toPointer<sdk_for_jni::Extra>(extra_ptr);
  extra->push_extra(toPointer<PerfettoTeHlExtra>(arg_ptr));
}

static void dev_perfetto_sdk_PerfettoTrackEventExtra_clear_args(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr) {
  sdk_for_jni::Extra* extra = toPointer<sdk_for_jni::Extra>(ptr);
  extra->clear_extras();
}

static void dev_perfetto_sdk_PerfettoTrackEventExtra_emit(JNIEnv* env,
                                                          jclass,
                                                          jint type,
                                                          jlong cat_ptr,
                                                          jstring name,
                                                          jlong extra_ptr) {
  sdk_for_jni::Category* category = toPointer<sdk_for_jni::Category>(cat_ptr);
  sdk_for_jni::Extra* extra = toPointer<sdk_for_jni::Extra>(extra_ptr);
  if (type == PERFETTO_TE_TYPE_COUNTER) {
    trace_event(type, category->get(), nullptr, extra);
    return;
  }
  PERFETTO_JNI_NO_AUTO_INIT char stack_buf[256];
  std::string heap_buf;
  const char* ascii_name =
      Utf16ToAsciiCstr(env, name, stack_buf, sizeof(stack_buf), &heap_buf);
  trace_event(type, category->get(), ascii_name, extra);
}

// Raw-proto layout (see PerfettoRawProtoEvent): [0, fields_size) are serialized
// TrackEvent fields, followed by name_size event name bytes.
constexpr size_t kMaxJavaEventSize = PERFETTO_TE_HL_MAX_RAW_PROTO_EVENT_SIZE;
constexpr size_t kStackEventBytes = 1024;
constexpr size_t kMaxKeptEventBytes = 16 * 1024;
constexpr uint8_t kEmptyJavaEventByte = 0;

// Reused per thread for copies of events larger than kStackEventBytes.
static std::vector<uint8_t>& LargeEventBytes() {
  static thread_local std::vector<uint8_t> bytes;
  return bytes;
}

// RAW_PROTO-only fast path (@CriticalNative on device, no JNI copy).
// `address` points to a non-movable byte[] kept reachable by Java until this
// returns, with bounds checked in Java against fields_size + name_size.
static void dev_perfetto_sdk_PerfettoTrackEventExtra_emit_raw_proto(
    PERFETTO_JNI_HOST_PARAMS_COMMA jint type,
    jlong cat_ptr,
    jlong track_ptr,
    jlong address,
    jint fields_size,
    jint name_size) {
  auto* category = toPointer<sdk_for_jni::Category>(cat_ptr);
  if (!category->get()->impl)
    return;
  const auto* bytes = toPointer<const uint8_t>(address);
  sdk_for_jni::trace_event_raw_proto(
      type, category->get(), reinterpret_cast<const char*>(bytes + fields_size),
      static_cast<size_t>(name_size), bytes, static_cast<size_t>(fields_size),
      toPointer<PerfettoTeHlExtra>(track_ptr));
}

// Checked path (@FastNative) for copied buffers (apps, host, Ravenwood, events
// over 16 KiB) and mixed EXTRAS + RAW_PROTO events (extras_ptr != 0).
// Avoids JVM critical-array pinning because trace writers may allocate or lock.
// Returns false without emitting or throwing on invalid input.
static jboolean dev_perfetto_sdk_PerfettoTrackEventExtra_emit_with_formats(
    JNIEnv* env,
    jclass,
    jint type,
    jlong cat_ptr,
    jint formats,
    jlong extras_ptr,
    jlong track_ptr,
    jbyteArray buffer,
    jlong address,
    jint fields_size,
    jint name_size,
    jint size) {
  const bool valid_layout =
      fields_size >= 0 && name_size >= 0 &&
      static_cast<size_t>(size) <= kMaxJavaEventSize &&
      static_cast<int64_t>(fields_size) + name_size <= size;
  if (!valid_layout ||
      (size && !address && (!buffer || size > env->GetArrayLength(buffer)))) {
    if (extras_ptr) {
      toPointer<sdk_for_jni::Extra>(extras_ptr)->clear_extras();
    }
    return false;
  }

  const uint8_t* bytes = &kEmptyJavaEventByte;
  // GetByteArrayRegion writes [0, size) and nothing reads past size.
  PERFETTO_JNI_NO_AUTO_INIT std::array<uint8_t, kStackEventBytes> stack_bytes;
  std::vector<uint8_t>* large_bytes = nullptr;

  if (address) {
    // Non-movable Java array: read in place without copying.
    bytes = toPointer<const uint8_t>(address);
  } else if (size) {
    // Copy Java bytes into the stack buffer, or a thread-local vector if larger
    // than kStackEventBytes.
    uint8_t* copy = stack_bytes.data();
    if (static_cast<size_t>(size) > stack_bytes.size()) {
      large_bytes = &LargeEventBytes();
      large_bytes->resize(static_cast<size_t>(size));
      copy = large_bytes->data();
    }
    env->GetByteArrayRegion(buffer, 0, size, reinterpret_cast<jbyte*>(copy));
    bytes = copy;
  }

  bool ok = true;
  auto* category = toPointer<sdk_for_jni::Category>(cat_ptr);
  if (category->get()->impl) {
    ok = sdk_for_jni::trace_event_with_formats(
        type, category->get(),
        reinterpret_cast<const char*>(bytes + fields_size),
        static_cast<size_t>(name_size), static_cast<uint32_t>(formats),
        toPointer<sdk_for_jni::Extra>(extras_ptr), bytes,
        static_cast<size_t>(fields_size),
        toPointer<PerfettoTeHlExtra>(track_ptr));
  } else if (extras_ptr) {
    toPointer<sdk_for_jni::Extra>(extras_ptr)->clear_extras();
  }

  // Free oversized thread-local buffers so a single large event (up to 1 MiB)
  // does not pin memory on this thread indefinitely.
  if (large_bytes && large_bytes->capacity() > kMaxKeptEventBytes) {
    std::vector<uint8_t>().swap(*large_bytes);
  }
  return ok;
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraProto_init(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(new sdk_for_jni::Proto());
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraProto_delete(
    PERFETTO_JNI_HOST_PARAMS) {
  return toJLong(&sdk_for_jni::Proto::delete_proto);
}

static jlong dev_perfetto_sdk_PerfettoTrackEventExtraProto_get_extra_ptr(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr) {
  sdk_for_jni::Proto* proto = toPointer<sdk_for_jni::Proto>(ptr);
  return toJLong(proto->get());
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraProto_add_field(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong proto_ptr,
    jlong arg_ptr) {
  sdk_for_jni::Proto* proto = toPointer<sdk_for_jni::Proto>(proto_ptr);
  proto->add_field(toPointer<PerfettoTeHlProtoField>(arg_ptr));
}

static void dev_perfetto_sdk_PerfettoTrackEventExtraProto_clear_fields(
    PERFETTO_JNI_HOST_PARAMS_COMMA jlong ptr) {
  sdk_for_jni::Proto* proto = toPointer<sdk_for_jni::Proto>(ptr);
  proto->clear_fields();
}

static const JNINativeMethod gExtraMethods[] = {
    {"native_init", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtra_init},
    {"native_delete", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtra_delete},
    {"native_add_arg", "(JJ)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtra_add_arg},
    {"native_clear_args", "(J)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtra_clear_args},
    {"native_emit", "(IJLjava/lang/String;J)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtra_emit},
    {"native_emit_raw_proto", "(IJJJII)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtra_emit_raw_proto},
    {"native_emit_with_formats", "(IJIJJ[BJIII)Z",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtra_emit_with_formats}};

static const JNINativeMethod gProtoMethods[] = {
    {"native_init", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraProto_init},
    {"native_delete", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraProto_delete},
    {"native_get_extra_ptr", "(J)J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraProto_get_extra_ptr},
    {"native_add_field", "(JJ)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraProto_add_field},
    {"native_clear_fields", "(J)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraProto_clear_fields}};

static const JNINativeMethod gArgMethods[] = {
    {"native_init", "(Ljava/lang/String;)J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraArg_init},
    {"native_delete", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraArg_delete},
    {"native_get_extra_ptr", "(J)J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraArg_get_extra_ptr},
    {"native_set_value_int64", "(JJ)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraArg_set_value_int64},
    {"native_set_value_bool", "(JZ)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraArg_set_value_bool},
    {"native_set_value_double", "(JD)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraArg_set_value_double},
    {"native_set_value_string", "(JLjava/lang/String;)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraArg_set_value_string},
};

static const JNINativeMethod gFieldMethods[] = {
    {"native_init", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraField_init},
    {"native_delete", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraField_delete},
    {"native_get_extra_ptr", "(J)J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraField_get_extra_ptr},
    {"native_set_value_int64", "(JJJ)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraField_set_value_int64},
    {"native_set_value_double", "(JJD)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraField_set_value_double},
    {"native_set_value_string", "(JJLjava/lang/String;)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraField_set_value_string},
    {"native_set_value_bytes", "(JJ[B)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraField_set_value_bytes},
    {"native_release_bytes", "(J)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraField_release_bytes},
    {"native_set_value_with_interning", "(JJLjava/lang/String;J)V",
     (void*)
         dev_perfetto_sdk_PerfettoTrackEventExtraField_set_value_with_interning},
};

static const JNINativeMethod gFieldNestedMethods[] = {
    {"native_init", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraFieldNested_init},
    {"native_delete", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraFieldNested_delete},
    {"native_get_extra_ptr", "(J)J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraFieldNested_get_extra_ptr},
    {"native_add_field", "(JJ)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraFieldNested_add_field},
    {"native_set_id", "(JJ)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraFieldNested_set_id}};

static const JNINativeMethod gFlowMethods[] = {
    {"native_init", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraFlow_init},
    {"native_delete", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraFlow_delete},
    {"native_set_process_flow", "(JJ)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraFlow_set_process_flow},
    {"native_set_process_terminating_flow", "(JJ)V",
     (void*)
         dev_perfetto_sdk_PerfettoTrackEventExtraFlow_set_process_terminating_flow},
    {"native_get_extra_ptr", "(J)J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraFlow_get_extra_ptr},
};

static const JNINativeMethod gNamedTrackMethods[] = {
    {"native_init", "(JLjava/lang/String;JZ)J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraNamedTrack_init},
    {"native_delete", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraNamedTrack_delete},
    {"native_get_extra_ptr", "(J)J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraNamedTrack_get_extra_ptr},
};

static const JNINativeMethod gNestedTracksMethods[] = {
    {"native_init", "(I[Ljava/lang/String;[J[I[I[I[Ljava/lang/String;[J)J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraNestedTracks_init},
    {"native_delete", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraNestedTracks_delete},
    {"native_get_extra_ptr", "(J)J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraNestedTracks_get_extra_ptr},
};

static const JNINativeMethod gCounterTrackMethods[] = {
    {"native_init", "(Ljava/lang/String;JZ)J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraCounterTrack_init},
    {"native_delete", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraCounterTrack_delete},
    {"native_get_extra_ptr", "(J)J",
     (void*)
         dev_perfetto_sdk_PerfettoTrackEventExtraCounterTrack_get_extra_ptr}};

static const JNINativeMethod gStateTrackMethods[] = {
    {"native_init", "(Ljava/lang/String;JZ)J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraStateTrack_init},
    {"native_delete", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraStateTrack_delete},
    {"native_get_extra_ptr", "(J)J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraStateTrack_get_extra_ptr}};

static const JNINativeMethod gCorrelationIdMethods[] = {
    {"native_init", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraCorrelationId_init},
    {"native_delete", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraCorrelationId_delete},
    {"native_get_extra_ptr", "(J)J",
     (void*)
         dev_perfetto_sdk_PerfettoTrackEventExtraCorrelationId_get_extra_ptr},
    {"native_set_value_int64", "(JJ)V",
     (void*)
         dev_perfetto_sdk_PerfettoTrackEventExtraCorrelationId_set_value_int64},
    {"native_set_value_string", "(JLjava/lang/String;)V",
     (void*)
         dev_perfetto_sdk_PerfettoTrackEventExtraCorrelationId_set_value_string}};

static const JNINativeMethod gCounterMethods[] = {
    {"native_init", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraCounter_init},
    {"native_delete", "()J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraCounter_delete},
    {"native_get_extra_ptr", "(J)J",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraCounter_get_extra_ptr},
    {"native_set_value_int64", "(JJ)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraCounter_set_value_int64},
    {"native_set_value_double", "(JD)V",
     (void*)dev_perfetto_sdk_PerfettoTrackEventExtraCounter_set_value_double}};

static const NativeClass kExtraClasses[] = {
    {TO_MAYBE_JAR_JAR_CLASS_NAME(
         "dev/perfetto/sdk/PerfettoTrackEventExtra$Arg"),
     gArgMethods, NELEM(gArgMethods)},
    {TO_MAYBE_JAR_JAR_CLASS_NAME(
         "dev/perfetto/sdk/PerfettoTrackEventExtra$Field"),
     gFieldMethods, NELEM(gFieldMethods)},
    {TO_MAYBE_JAR_JAR_CLASS_NAME(
         "dev/perfetto/sdk/PerfettoTrackEventExtra$FieldNested"),
     gFieldNestedMethods, NELEM(gFieldNestedMethods)},
    {TO_MAYBE_JAR_JAR_CLASS_NAME("dev/perfetto/sdk/PerfettoTrackEventExtra"),
     gExtraMethods, NELEM(gExtraMethods)},
    {TO_MAYBE_JAR_JAR_CLASS_NAME(
         "dev/perfetto/sdk/PerfettoTrackEventExtra$Proto"),
     gProtoMethods, NELEM(gProtoMethods)},
    {TO_MAYBE_JAR_JAR_CLASS_NAME(
         "dev/perfetto/sdk/PerfettoTrackEventExtra$Flow"),
     gFlowMethods, NELEM(gFlowMethods)},
    {TO_MAYBE_JAR_JAR_CLASS_NAME(
         "dev/perfetto/sdk/PerfettoTrackEventExtra$NamedTrack"),
     gNamedTrackMethods, NELEM(gNamedTrackMethods)},
    {TO_MAYBE_JAR_JAR_CLASS_NAME(
         "dev/perfetto/sdk/PerfettoTrackEventExtra$NestedTracks"),
     gNestedTracksMethods, NELEM(gNestedTracksMethods)},
    {TO_MAYBE_JAR_JAR_CLASS_NAME(
         "dev/perfetto/sdk/PerfettoTrackEventExtra$CounterTrack"),
     gCounterTrackMethods, NELEM(gCounterTrackMethods)},
    {TO_MAYBE_JAR_JAR_CLASS_NAME(
         "dev/perfetto/sdk/PerfettoTrackEventExtra$StateTrack"),
     gStateTrackMethods, NELEM(gStateTrackMethods)},
    {TO_MAYBE_JAR_JAR_CLASS_NAME(
         "dev/perfetto/sdk/PerfettoTrackEventExtra$Counter"),
     gCounterMethods, NELEM(gCounterMethods)},
    {TO_MAYBE_JAR_JAR_CLASS_NAME(
         "dev/perfetto/sdk/PerfettoTrackEventExtra$CorrelationId"),
     gCorrelationIdMethods, NELEM(gCorrelationIdMethods)},
};

bool register_dev_perfetto_sdk_PerfettoTrackEventExtra(JNIEnv* env) {
  return RegisterNativeClassesMayFail(env, kExtraClasses, NELEM(kExtraClasses));
}

void unregister_dev_perfetto_sdk_PerfettoTrackEventExtra(JNIEnv* env) {
  UnregisterNativeClasses(env, kExtraClasses, NELEM(kExtraClasses));
}

}  // namespace jni
}  // namespace perfetto
