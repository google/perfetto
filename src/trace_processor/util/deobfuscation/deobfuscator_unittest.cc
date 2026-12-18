/*
 * Copyright (C) 2019 The Android Open Source Project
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

#include "src/trace_processor/util/deobfuscation/deobfuscator.h"

#include <cstring>
#include <string>
#include <utility>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/string_utils.h"
#include "protos/perfetto/trace/profiling/deobfuscation.pbzero.h"
#include "protos/perfetto/trace/trace.pbzero.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::profiling {

bool operator==(const ObfuscatedClass& a, const ObfuscatedClass& b);
bool operator==(const ObfuscatedClass& a, const ObfuscatedClass& b) {
  return a.deobfuscated_name() == b.deobfuscated_name() &&
         a.deobfuscated_fields() == b.deobfuscated_fields() &&
         a.deobfuscated_methods() == b.deobfuscated_methods();
}

namespace {

using ::testing::_;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Pair;

char g_last_log_message[256];

TEST(ProguardParserTest, ReadClass) {
  ProguardParser p;
  ASSERT_TRUE(
      p.AddLine(
           "android.arch.core.executor.ArchTaskExecutor -> android.arch.a.a.a:")
          .ok());
  ASSERT_THAT(p.ConsumeMapping(),
              ElementsAre(std::pair<std::string, ObfuscatedClass>(
                  "android.arch.a.a.a",
                  "android.arch.core.executor.ArchTaskExecutor")));
}

TEST(ProguardParserTest, MissingColon) {
  ProguardParser p;
  ASSERT_FALSE(
      p.AddLine(
           "android.arch.core.executor.ArchTaskExecutor -> android.arch.a.a.a")
          .ok());
}

TEST(ProguardParserTest, UnexpectedMember) {
  ProguardParser p;
  ASSERT_FALSE(
      p.AddLine("    android.arch.core.executor.TaskExecutor mDelegate -> b")
          .ok());
}

TEST(ProguardParserTest, Member) {
  ProguardParser p;
  ASSERT_TRUE(
      p.AddLine(
           "android.arch.core.executor.ArchTaskExecutor -> android.arch.a.a.a:")
          .ok());
  ASSERT_TRUE(
      p.AddLine("    android.arch.core.executor.TaskExecutor mDelegate -> b")
          .ok());
  auto mapping = p.ConsumeMapping();
  ASSERT_THAT(mapping, ElementsAre(Pair("android.arch.a.a.a", _)));
  const auto& cls = mapping.find("android.arch.a.a.a")->second;
  EXPECT_EQ(cls.deobfuscated_name(),
            "android.arch.core.executor.ArchTaskExecutor");
  EXPECT_THAT(cls.deobfuscated_fields(), ElementsAre(Pair("b", "mDelegate")));
  EXPECT_THAT(cls.deobfuscated_methods(), testing::IsEmpty());
}

TEST(ProguardParserTest, Method) {
  ProguardParser p;
  ASSERT_TRUE(
      p.AddLine(
           "android.arch.core.executor.ArchTaskExecutor -> android.arch.a.a.a:")
          .ok());
  ASSERT_TRUE(p.AddLine("    15:15:boolean isMainThread():116:116 -> b").ok());
  auto mapping = p.ConsumeMapping();
  ASSERT_THAT(mapping, ElementsAre(Pair("android.arch.a.a.a", _)));
  EXPECT_THAT(
      mapping.find("android.arch.a.a.a")->second.deobfuscated_methods(),
      ElementsAre(Pair(
          "b", "android.arch.core.executor.ArchTaskExecutor.isMainThread")));
}

TEST(ProguardParserTest, AmbiguousMethodSameCls) {
  ProguardParser p;
  ASSERT_TRUE(
      p.AddLine(
           "android.arch.core.executor.ArchTaskExecutor -> android.arch.a.a.a:")
          .ok());
  ASSERT_TRUE(p.AddLine("    15:15:boolean isMainThread():116:116 -> b").ok());
  ASSERT_TRUE(
      p.AddLine("    15:15:boolean somethingDifferent(int):116:116 -> b").ok());
  auto mapping = p.ConsumeMapping();
  ASSERT_THAT(mapping, ElementsAre(Pair("android.arch.a.a.a", _)));
  // Two different methods map to same obfuscated name - joined with " | "
  EXPECT_THAT(
      mapping.find("android.arch.a.a.a")->second.deobfuscated_methods(),
      ElementsAre(Pair(
          "b",
          "android.arch.core.executor.ArchTaskExecutor.isMainThread | "
          "android.arch.core.executor.ArchTaskExecutor.somethingDifferent")));
}

TEST(ProguardParserTest, AmbiguousMethodDifferentCls) {
  ProguardParser p;
  ASSERT_TRUE(
      p.AddLine(
           "android.arch.core.executor.ArchTaskExecutor -> android.arch.a.a.a:")
          .ok());
  ASSERT_TRUE(p.AddLine("    15:15:boolean isMainThread():116:116 -> b").ok());
  ASSERT_TRUE(
      p.AddLine("    15:15:boolean Foo.somethingDifferent(int):116:116 -> b")
          .ok());
  auto mapping = p.ConsumeMapping();
  ASSERT_THAT(mapping, ElementsAre(Pair("android.arch.a.a.a", _)));
  EXPECT_THAT(mapping.find("android.arch.a.a.a")->second.deobfuscated_methods(),
              ElementsAre(Pair(
                  "b",
                  "Foo.somethingDifferent | "
                  "android.arch.core.executor.ArchTaskExecutor.isMainThread")));
}

TEST(ProguardParserTest, AmbiguousMethodSameAndDifferentCls) {
  ProguardParser p;
  ASSERT_TRUE(
      p.AddLine(
           "android.arch.core.executor.ArchTaskExecutor -> android.arch.a.a.a:")
          .ok());
  ASSERT_TRUE(p.AddLine("    15:15:boolean isMainThread():116:116 -> b").ok());
  ASSERT_TRUE(p.AddLine("    15:15:boolean what(String):116:116 -> b").ok());
  ASSERT_TRUE(
      p.AddLine("    15:15:boolean Foo.somethingDifferent(int):116:116 -> b")
          .ok());
  auto mapping = p.ConsumeMapping();
  ASSERT_THAT(mapping, ElementsAre(Pair("android.arch.a.a.a", _)));
  // All unique fully-qualified names joined with " | "
  EXPECT_THAT(mapping.find("android.arch.a.a.a")->second.deobfuscated_methods(),
              ElementsAre(Pair(
                  "b",
                  "Foo.somethingDifferent | "
                  "android.arch.core.executor.ArchTaskExecutor.isMainThread | "
                  "android.arch.core.executor.ArchTaskExecutor.what")));
}

TEST(ProguardParserTest, AmbiguousMethodSameAndDifferentCls2) {
  ProguardParser p;
  ASSERT_TRUE(
      p.AddLine(
           "android.arch.core.executor.ArchTaskExecutor -> android.arch.a.a.a:")
          .ok());
  ASSERT_TRUE(p.AddLine("    15:15:boolean isMainThread():116:116 -> b").ok());
  ASSERT_TRUE(p.AddLine("    15:15:boolean what(String):116:116 -> b").ok());
  ASSERT_TRUE(
      p.AddLine("    15:15:boolean Foo.somethingDifferent(int):116:116 -> b")
          .ok());
  ASSERT_TRUE(
      p.AddLine("    15:15:boolean Foo.third(int,int):116:116 -> b").ok());
  auto mapping = p.ConsumeMapping();
  ASSERT_THAT(mapping, ElementsAre(Pair("android.arch.a.a.a", _)));
  // All unique fully-qualified names joined with " | "
  EXPECT_THAT(mapping.find("android.arch.a.a.a")->second.deobfuscated_methods(),
              ElementsAre(Pair(
                  "b",
                  "Foo.somethingDifferent | "
                  "Foo.third | "
                  "android.arch.core.executor.ArchTaskExecutor.isMainThread | "
                  "android.arch.core.executor.ArchTaskExecutor.what")));
}

TEST(ProguardParserTest, DuplicateClass) {
  ProguardParser p;
  ASSERT_TRUE(
      p.AddLine(
           "android.arch.core.executor.ArchTaskExecutor -> android.arch.a.a.a:")
          .ok());
  ASSERT_FALSE(p.AddLine("android.arch.core.executor.ArchTaskExecutor2 -> "
                         "android.arch.a.a.a:")
                   .ok());
}

TEST(ProguardParserTest, DuplicateField) {
  ProguardParser p;
  ASSERT_TRUE(
      p.AddLine(
           "android.arch.core.executor.ArchTaskExecutor -> android.arch.a.a.a:")
          .ok());
  ASSERT_TRUE(
      p.AddLine("    android.arch.core.executor.TaskExecutor mDelegate -> b")
          .ok());
  ASSERT_FALSE(
      p.AddLine("    android.arch.core.executor.TaskExecutor mDelegate2 -> b")
          .ok());
}

TEST(ProguardParserTest, DuplicateMethod) {
  ProguardParser p;
  ASSERT_TRUE(
      p.AddLine(
           "android.arch.core.executor.ArchTaskExecutor -> android.arch.a.a.a:")
          .ok());
  ASSERT_TRUE(p.AddLine("    15:15:boolean isMainThread():116:116 -> b").ok());
  ASSERT_TRUE(
      p.AddLine("    15:15:boolean doSomething(boolean):116:116 -> b").ok());
}

TEST(ProguardParserTest, DuplicateFieldSame) {
  ProguardParser p;
  ASSERT_TRUE(
      p.AddLine(
           "android.arch.core.executor.ArchTaskExecutor -> android.arch.a.a.a:")
          .ok());
  ASSERT_TRUE(
      p.AddLine("    android.arch.core.executor.TaskExecutor mDelegate -> b")
          .ok());
  ASSERT_TRUE(
      p.AddLine(
           "    1:1:android.arch.core.executor.TaskExecutor mDelegate -> b")
          .ok());
}

TEST(ProguardParserTest, EmptyLinesAndComments) {
  ProguardParser p;
  const char input[] = R"(
# comment

Example$$Class -> C:

    int first -> q
    # indented comment
    long second -> o
)";

  ASSERT_TRUE(p.AddLines(std::string(input)));
  auto mapping = p.ConsumeMapping();
  ASSERT_THAT(mapping, ElementsAre(Pair("C", _)));
  const auto& cls = mapping.find("C")->second;
  EXPECT_EQ(cls.deobfuscated_name(), "Example$$Class");
  EXPECT_THAT(cls.deobfuscated_fields(),
              ElementsAre(Pair("o", "second"), Pair("q", "first")));
  EXPECT_THAT(cls.deobfuscated_methods(), testing::IsEmpty());
}

TEST(ProguardParserTest,
     MappingVersionPre2_4MarksObfuscatedClassesUnknownMerged) {
  ProguardParser p;
  const char input[] = R"(# compiler: R8
# {"id":"com.android.tools.r8.mapping","version":"2.3"}
com.example.KeptClass -> com.example.KeptClass:
com.example.ObfuscatedClass -> a.b:
)";
  ASSERT_TRUE(p.AddLines(std::string(input)));
  auto mapping = p.ConsumeMapping();
  ASSERT_EQ(mapping.size(), 2u);
  EXPECT_FALSE(
      mapping.at("com.example.KeptClass").has_unknown_merged_classes());
  EXPECT_TRUE(mapping.at("a.b").has_unknown_merged_classes());
}

TEST(ProguardParserTest, MergedClassesCommentMarksUnknown) {
  ProguardParser p;
  const char input[] =
      R"(# {"id":"com.android.tools.r8.mapping","version":"2.4"}
MERGED$$CLASS$$A -> C:
# {"id":"com.android.tools.r8.mergedClasses","additionalMappings":["$$0","$$1"],"syntheticOrigin":true}
A -> C$$0:
B -> C$$1:
com.example.Base -> D:
# {"id":"com.android.tools.r8.mergedClasses","additionalMappings":["$$A"]}
com.example.Super -> D$$A:
# {"id":"com.android.tools.r8.uninstantiated"}
com.example.Unmerged -> u:
)";
  ASSERT_TRUE(p.AddLines(std::string(input)));
  auto mapping = p.ConsumeMapping();
  ASSERT_EQ(mapping.size(), 6u);
  // Any class carrying the comment is marked, whether or not its left-hand
  // side is a real class.
  EXPECT_TRUE(mapping.at("C").has_unknown_merged_classes());
  EXPECT_TRUE(mapping.at("D").has_unknown_merged_classes());
  EXPECT_FALSE(mapping.at("C$$0").has_unknown_merged_classes());
  EXPECT_FALSE(mapping.at("C$$1").has_unknown_merged_classes());
  EXPECT_FALSE(mapping.at("D$$A").has_unknown_merged_classes());
  EXPECT_FALSE(mapping.at("u").has_unknown_merged_classes());

  // Only the merged classes are marked in the emitted deobfuscation packet.
  std::string serialized;
  MakeDeobfuscationPackets("pkg", mapping,
                           [&](const std::string& s) { serialized = s; });
  protos::pbzero::Trace::Decoder trace(serialized);
  ASSERT_TRUE(trace.has_packet());
  protos::pbzero::TracePacket::Decoder packet(*trace.packet());
  ASSERT_TRUE(packet.has_deobfuscation_mapping());
  protos::pbzero::DeobfuscationMapping::Decoder dm(
      packet.deobfuscation_mapping());
  size_t classes_seen = 0;
  for (auto it = dm.obfuscated_classes(); it; ++it, ++classes_seen) {
    protos::pbzero::ObfuscatedClass::Decoder cls(*it);
    std::string name = cls.obfuscated_name().ToStdString();
    bool expected_merged = (name == "C" || name == "D");
    EXPECT_EQ(cls.has_merged_classes(), expected_merged) << name;
    if (cls.has_merged_classes()) {
      protos::pbzero::ObfuscatedClass::MergedClasses::Decoder mcs(
          cls.merged_classes());
      EXPECT_TRUE(mcs.unknown_merged_classes()) << name;
    }
  }
  EXPECT_EQ(classes_seen, 6u);
}

TEST(ProguardParserTest, MappingVersion2_4DoesNotMarkUnmergedClasses) {
  ProguardParser p;
  const char input[] = R"(# compiler: R8
# {"id":"com.android.tools.r8.mapping","version":"2.4"}
com.example.ObfuscatedClass -> a.b:
)";
  ASSERT_TRUE(p.AddLines(std::string(input)));
  auto mapping = p.ConsumeMapping();
  ASSERT_EQ(mapping.size(), 1u);
  EXPECT_FALSE(mapping.at("a.b").has_unknown_merged_classes());
}

TEST(ProguardParserTest,
     MappingVersionNonStringMarksObfuscatedClassesUnknownMerged) {
  ProguardParser p;
  // A version that is not a string is ignored, so the mapping is treated as
  // not recording merged classes.
  const char input[] = R"(# compiler: R8
# {"id":"com.android.tools.r8.mapping","version":["2.4"]}
com.example.ObfuscatedClass -> a.b:
)";
  ASSERT_TRUE(p.AddLines(std::string(input)));
  auto mapping = p.ConsumeMapping();
  ASSERT_EQ(mapping.size(), 1u);
  EXPECT_TRUE(mapping.at("a.b").has_unknown_merged_classes());
}

// =============================================================================
// R8 Retrace Compatibility Tests
//
// These tests verify parsing of R8 mapping formats. They correspond to the
// diff tests in
// test/trace_processor/diff_tests/parser/profiling/r8_retrace_compat/
//
// Reference:
// https://r8.googlesource.com/r8/+/refs/heads/main/src/test/java/com/android/tools/r8/retrace/stacksamples/
// =============================================================================

// MethodWithInlinePositionsStackSampleRetraceTest
// https://r8.googlesource.com/r8/+/refs/heads/main/src/test/java/com/android/tools/r8/retrace/stacksamples/MethodWithInlinePositionsStackSampleRetraceTest.java
//
// R8 mapping format for inline positions:
//   com.example.Main -> a:
//       1:1:void foo():54:54 -> a
//       1:1:void test():50 -> a
//       2:2:void bar():59:59 -> a
//       2:2:void foo():55 -> a
//       2:2:void test():50 -> a
//
// At obfuscated line 1: foo() was inlined into test()
// At obfuscated line 2: bar() was inlined into foo() which was inlined into
// test()
//
// R8 expected behavior: Without line number context, method `a` should resolve
// to `test` (the outermost non-inlined method).
TEST(ProguardParserTest, R8InlinePositions) {
  ProguardParser p;
  const char input[] = R"(
com.example.Main -> a:
    1:1:void foo():54:54 -> a
    1:1:void test():50 -> a
    2:2:void bar():59:59 -> a
    2:2:void foo():55 -> a
    2:2:void test():50 -> a
    3:3:void baz():64:64 -> a
    3:3:void bar():60 -> a
    3:3:void foo():55 -> a
    3:3:void test():50 -> a
)";

  ASSERT_TRUE(p.AddLines(std::string(input)));
  auto mapping = p.ConsumeMapping();
  ASSERT_THAT(mapping, ElementsAre(Pair("a", _)));
  // R8 expected: Without line context, resolve to outermost method `test`.
  EXPECT_THAT(mapping.find("a")->second.deobfuscated_methods(),
              ElementsAre(Pair("a", "com.example.Main.test")));
}

// HorizontalClassMergingStackSampleRetraceTest
// https://r8.googlesource.com/r8/+/refs/heads/main/src/test/java/com/android/tools/r8/retrace/stacksamples/HorizontalClassMergingStackSampleRetraceTest.java
//
// R8 mapping: Class B merged into A. Methods from B now on class A but should
// retrace to original class B.
//   com.example.A -> a:
//       void foo() -> c
//   com.example.B -> a:
//       void bar() -> b
//       void baz() -> a  # ambiguous with A.baz if it existed
//
// Expected: Methods should resolve to their ORIGINAL class, not the merged
// class
TEST(ProguardParserTest, R8HorizontalClassMerging) {
  ProguardParser p;
  // When two classes map to the same obfuscated name, the parser should error
  // since it's a duplicate class mapping.
  ASSERT_TRUE(p.AddLine("com.example.A -> a:").ok());
  ASSERT_TRUE(p.AddLine("    void foo() -> c").ok());
  // This should fail - duplicate obfuscated class name
  ASSERT_FALSE(p.AddLine("com.example.B -> a:").ok());
}

// For horizontal class merging to work, R8 actually outputs methods with
// qualified names pointing to original class
TEST(ProguardParserTest, R8HorizontalClassMergingQualifiedMethods) {
  ProguardParser p;
  const char input[] = R"(
com.example.A -> a:
    void foo() -> c
    void com.example.B.bar() -> b
    void baz() -> a
)";

  ASSERT_TRUE(p.AddLines(std::string(input)));
  auto mapping = p.ConsumeMapping();
  ASSERT_THAT(mapping, ElementsAre(Pair("a", _)));
  EXPECT_THAT(mapping.find("a")->second.deobfuscated_methods(),
              ElementsAre(Pair("a", "com.example.A.baz"),
                          Pair("b", "com.example.B.bar"),
                          Pair("c", "com.example.A.foo")));
}

// MethodWithOverloadStackSampleRetraceTest
// https://r8.googlesource.com/r8/+/refs/heads/main/src/test/java/com/android/tools/r8/retrace/stacksamples/MethodWithOverloadStackSampleRetraceTest.java
//
// R8 mapping: Overloaded methods with same name but different return types
// get different obfuscated names.
TEST(ProguardParserTest, R8MethodOverload) {
  ProguardParser p;
  const char input[] = R"(
com.example.StringSupplier -> b:
    java.lang.Object get() -> a
    java.lang.String get() -> b
)";

  ASSERT_TRUE(p.AddLines(std::string(input)));
  auto mapping = p.ConsumeMapping();
  ASSERT_THAT(mapping, ElementsAre(Pair("b", _)));
  // Both map to "get" - different obfuscated names for different overloads
  EXPECT_THAT(mapping.find("b")->second.deobfuscated_methods(),
              ElementsAre(Pair("a", "com.example.StringSupplier.get"),
                          Pair("b", "com.example.StringSupplier.get")));
}

// StaticizedMethodStackSampleRetraceTest
// https://r8.googlesource.com/r8/+/refs/heads/main/src/test/java/com/android/tools/r8/retrace/stacksamples/StaticizedMethodStackSampleRetraceTest.java
//
// R8 mapping: Instance method test() was made static.
// Simple case that should work with basic name resolution.
TEST(ProguardParserTest, R8StaticizedMethod) {
  ProguardParser p;
  const char input[] = R"(
com.example.Main -> a:
    void test() -> a
)";

  ASSERT_TRUE(p.AddLines(std::string(input)));
  auto mapping = p.ConsumeMapping();
  ASSERT_THAT(mapping, ElementsAre(Pair("a", _)));
  EXPECT_THAT(mapping.find("a")->second.deobfuscated_methods(),
              ElementsAre(Pair("a", "com.example.Main.test")));
}

// VerticalClassMergingStackSampleRetraceTest
// https://r8.googlesource.com/r8/+/refs/heads/main/src/test/java/com/android/tools/r8/retrace/stacksamples/VerticalClassMergingStackSampleRetraceTest.java
//
// R8 mapping: Class A merged into subclass B. Methods from A appear with
// qualified names on obfuscated class.
TEST(ProguardParserTest, R8VerticalClassMerging) {
  ProguardParser p;
  const char input[] = R"(
com.example.B -> a:
    void com.example.A.foo() -> d
    void com.example.A.bar() -> b
    void com.example.A.baz() -> c
    void bar() -> a
)";

  ASSERT_TRUE(p.AddLines(std::string(input)));
  auto mapping = p.ConsumeMapping();
  ASSERT_THAT(mapping, ElementsAre(Pair("a", _)));
  EXPECT_THAT(mapping.find("a")->second.deobfuscated_methods(),
              ElementsAre(Pair("a", "com.example.B.bar"),
                          Pair("b", "com.example.A.bar"),
                          Pair("c", "com.example.A.baz"),
                          Pair("d", "com.example.A.foo")));
}

TEST(ProguardParserTest, R8RemovedClassDuplicates) {
  ProguardParser p;
  const char input[] = R"(
com.example.Kept -> a:
    int field -> b

# L8 Desugaring Mapping
j$.util.DesugarA -> R8$$REMOVED$$CLASS$$0:
    int x -> c
j$.util.DesugarB -> R8$$REMOVED$$CLASS$$0:
    int y -> c
    void z() -> d
j$.util.DesugarC -> L8$$REMOVED$$CLASS$$0:
com.example.After -> e:
    int field -> f
)";

  ASSERT_TRUE(p.AddLines(std::string(input)));
  auto mapping = p.ConsumeMapping();
  EXPECT_THAT(mapping, ElementsAre(Pair("a", _), Pair("e", _)));
  EXPECT_THAT(mapping.find("a")->second.deobfuscated_fields(),
              ElementsAre(Pair("b", "field")));
  EXPECT_THAT(mapping.find("e")->second.deobfuscated_fields(),
              ElementsAre(Pair("f", "field")));
}

TEST(ProguardParserTest, ErrorLineNumberCountsBlankLines) {
  ProguardParser p;
  // Line 1: com.example.A, line 2: blank, line 3: com.example.B,
  // line 4: com.example.C (duplicate of a).
  const char input[] =
      "com.example.A -> a:\n"
      "\n"
      "com.example.B -> b:\n"
      "com.example.C -> a:\n";

  g_last_log_message[0] = '\0';
  base::SetLogMessageCallback(+[](base::LogMessageCallbackArgs args) {
    base::SprintfTrunc(g_last_log_message, sizeof(g_last_log_message), "%s",
                       args.message);
  });
  bool ok = p.AddLines(std::string(input));
  base::SetLogMessageCallback(nullptr);
  EXPECT_FALSE(ok);
  EXPECT_NE(strstr(g_last_log_message, "(line 4): Duplicate class."), nullptr)
      << g_last_log_message;
}

}  // namespace
}  // namespace perfetto::profiling
