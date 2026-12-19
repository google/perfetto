/*
 * Copyright (C) 2026 The Android Open Source Project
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

#include "src/traced/probes/ftrace/test/fake_tracefs.h"

#include <fcntl.h>

#include <algorithm>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/string_splitter.h"
#include "perfetto/ext/base/string_utils.h"

namespace perfetto {
namespace {

// Returns "group:name" if |path| is "events/group/name/enable", "" if not.
std::string EventForEnablePath(const std::string& path) {
  std::vector<std::string> parts = base::SplitString(path, "/");
  if (parts.size() != 4 || parts[0] != "events" || parts[3] != "enable")
    return "";
  return parts[1] + ":" + parts[2];
}

}  // namespace

// FakeTracefs::Files

FakeTracefs::Files::Files() {
  // The control files of a freshly booted tracefs, as found on a Linux
  // desktop. Kernels boot with tracing_on set to 1, but Android turns it off
  // during boot. The code under test should work with both.
  SetFile("tracing_on", "0\n");
  SetFile("current_tracer", "nop\n");
  SetFile("trace_clock",
          "[local] global counter uptime perf mono mono_raw boot tai\n");
  SetFile("trace", "");
  SetFile("trace_marker", "");
  SetFile("buffer_size_kb", "7 (expanded: 1408)\n");
  SetFile("buffer_percent", "50\n");
  SetFile("tracing_cpumask", "1\n");
  SetFile("events/enable", "0\n");
  SetFile("set_event", "");
  SetFile("set_event_pid", "");
  // The kernel shows "#### all functions enabled ####" for the empty filter
  // files. Nothing reads them, so the fake doesn't bother.
  SetFile("set_ftrace_filter", "");
  SetFile("set_graph_function", "");
  SetFile("max_graph_depth", "0\n");
  SetFile("kprobe_events", "");
  SetFile("options/record-tgid", "0\n");
  SetFile("options/trace_printk", "1\n");
}

FakeTracefs::Files::~Files() = default;

void FakeTracefs::Files::SetFile(const std::string& path,
                                 const std::string& contents) {
  files_[path] = contents;
  if (std::string event = EventForEnablePath(path); !event.empty()) {
    PERFETTO_CHECK(
        SetEventEnabled(event, base::TrimWhitespace(contents) == "1"));
  } else if (path == "set_event") {
    DisableEnabledEvents();
    for (base::StringSplitter ss(contents, '\n'); ss.Next();)
      PERFETTO_CHECK(SetEventEnabled(ss.cur_token(), true));
  }
}

std::string FakeTracefs::Files::GetFile(const std::string& path) const {
  std::string contents;
  Read(path, &contents);
  return contents;
}

bool FakeTracefs::Files::HasFile(const std::string& path) const {
  return files_.count(path) != 0;
}

void FakeTracefs::Files::RemoveFile(const std::string& path) {
  files_.erase(path);
}

void FakeTracefs::Files::AddEvent(const std::string& group,
                                  const std::string& name,
                                  const std::string& format) {
  std::string dir = "events/" + group + "/" + name + "/";
  SetFile(dir + "format", format);
  SetFile(dir + "enable", "0");
}

std::vector<std::string> FakeTracefs::Files::TakeWrites() {
  std::vector<std::string> writes;
  writes.swap(writes_);
  return writes;
}

bool FakeTracefs::Files::SetEventEnabled(const std::string& group_and_name,
                                         bool enabled) {
  size_t colon = group_and_name.find(':');
  if (colon == std::string::npos)
    return false;
  std::string event_dir = "events/" + group_and_name.substr(0, colon) + "/" +
                          group_and_name.substr(colon + 1) + "/";
  auto first_file = files_.lower_bound(event_dir);
  if (first_file == files_.end() ||
      !base::StartsWith(first_file->first, event_dir)) {
    return false;  // No such event.
  }
  if (auto file = files_.find(event_dir + "enable"); file != files_.end())
    file->second = enabled ? "1" : "0";
  auto it =
      std::find(enabled_events_.begin(), enabled_events_.end(), group_and_name);
  if (enabled && it == enabled_events_.end())
    enabled_events_.push_back(group_and_name);
  if (!enabled && it != enabled_events_.end())
    enabled_events_.erase(it);
  return true;
}

void FakeTracefs::Files::DisableEnabledEvents() {
  std::vector<std::string> events = enabled_events_;
  for (const std::string& event : events)
    SetEventEnabled(event, false);
}

bool FakeTracefs::Files::Read(const std::string& path,
                              std::string* contents) const {
  auto it = files_.find(path);
  if (it == files_.end())
    return false;
  if (path == "set_event") {
    contents->clear();
    for (const std::string& event : enabled_events_)
      *contents += event + "\n";
    return true;
  }
  *contents = it->second;
  return true;
}

bool FakeTracefs::Files::Write(const std::string& path,
                               const std::string& str) {
  writes_.push_back("write " + path + " " + str);
  auto it = files_.find(path);
  if (it == files_.end())
    return false;
  if (std::string event = EventForEnablePath(path); !event.empty()) {
    if (str != "0" && str != "1")
      return false;
    return SetEventEnabled(event, str == "1");
  }
  if (path == "set_event") {
    DisableEnabledEvents();
    writes_.pop_back();  // Logged as an append below.
    return Append(path, str);
  }
  if (path == "events/enable" && str == "0")
    DisableEnabledEvents();
  if (path == "trace_clock")
    return SelectClock(&it->second, str);
  it->second = str;
  return true;
}

bool FakeTracefs::Files::SelectClock(std::string* trace_clock,
                                     const std::string& clock) {
  std::vector<std::string> clocks =
      base::SplitString(base::TrimWhitespace(*trace_clock), " ");
  bool found = false;
  for (std::string& c : clocks) {
    if (base::StartsWith(c, "[") && base::EndsWith(c, "]"))
      c = c.substr(1, c.size() - 2);
    if (c == clock) {
      found = true;
      c = "[" + c + "]";
    }
  }
  if (!found)
    return false;
  *trace_clock = base::Join(clocks, " ");
  return true;
}

bool FakeTracefs::Files::Append(const std::string& path,
                                const std::string& str) {
  writes_.push_back("append " + path + " " + str);
  auto it = files_.find(path);
  if (it == files_.end())
    return false;
  if (path == "set_event") {
    for (base::StringSplitter ss(str, '\n'); ss.Next();) {
      std::string event = ss.cur_token();
      bool enable = !base::StartsWith(event, "!");
      if (!SetEventEnabled(enable ? event : event.substr(1), enable))
        return false;
    }
    return true;
  }
  it->second += str;
  return true;
}

bool FakeTracefs::Files::Clear(const std::string& path) {
  writes_.push_back("clear " + path);
  auto it = files_.find(path);
  if (it == files_.end())
    return false;
  if (path == "set_event")
    DisableEnabledEvents();
  it->second.clear();
  return true;
}

std::set<std::string> FakeTracefs::Files::ListDirectories(
    const std::string& path) const {
  // Directories are implied by the files below them.
  std::string prefix = path + "/";
  std::set<std::string> names;
  for (auto it = files_.lower_bound(prefix);
       it != files_.end() && base::StartsWith(it->first, prefix); ++it) {
    std::string rest = it->first.substr(prefix.size());
    size_t slash = rest.find('/');
    if (slash != std::string::npos)
      names.insert(rest.substr(0, slash));
  }
  return names;
}

// FakeTracefs

FakeTracefs::FakeTracefs(const std::string& root, std::shared_ptr<Files> files)
    : Tracefs(root), files_(std::move(files)) {
  PERFETTO_CHECK(files_);
}

FakeTracefs::~FakeTracefs() = default;

std::string FakeTracefs::ToFilesPath(const std::string& path) const {
  // Tolerate paths built as root + "/file".
  return base::StripPrefix(base::ReplaceAll(path, "//", "/"), GetRootPath());
}

void FakeTracefs::SetFile(const std::string& path,
                          const std::string& contents) {
  files_->SetFile(ToFilesPath(path), contents);
}

std::string FakeTracefs::GetFile(const std::string& path) const {
  return files_->GetFile(ToFilesPath(path));
}

bool FakeTracefs::HasFile(const std::string& path) const {
  return files_->HasFile(ToFilesPath(path));
}

void FakeTracefs::RemoveFile(const std::string& path) {
  files_->RemoveFile(ToFilesPath(path));
}

void FakeTracefs::AddEvent(const std::string& group,
                           const std::string& name,
                           const std::string& format) {
  files_->AddEvent(group, name, format);
}

std::vector<std::string> FakeTracefs::TakeWrites() {
  return files_->TakeWrites();
}

void FakeTracefs::SetNumberOfCpus(size_t total, size_t online) {
  num_cpus_ = total;
  num_online_cpus_ = online;
}

size_t FakeTracefs::NumberOfCpus() const {
  return num_cpus_;
}

size_t FakeTracefs::NumberOfOnlineCpus() const {
  return num_online_cpus_;
}

const std::set<std::string> FakeTracefs::GetEventNamesForGroup(
    const std::string& path) const {
  return files_->ListDirectories(path);
}

base::ScopedFile FakeTracefs::OpenPipeForCpu(size_t) {
  return base::OpenFile("/dev/null", O_RDONLY);
}

bool FakeTracefs::WriteToFile(const std::string& path, const std::string& str) {
  return files_->Write(ToFilesPath(path), str);
}

bool FakeTracefs::AppendToFile(const std::string& path,
                               const std::string& str) {
  return files_->Append(ToFilesPath(path), str);
}

bool FakeTracefs::ClearFile(const std::string& path) {
  return files_->Clear(ToFilesPath(path));
}

bool FakeTracefs::IsFileWriteable(const std::string& path) {
  return HasFile(path);
}

bool FakeTracefs::IsFileReadable(const std::string& path) {
  return HasFile(path);
}

char FakeTracefs::ReadOneCharFromFile(const std::string& path) {
  std::string contents = GetFile(path);
  return contents.empty() ? '\0' : contents[0];
}

bool FakeTracefs::ReadFile(const std::string& path, std::string* str) const {
  return files_->Read(ToFilesPath(path), str);
}

}  // namespace perfetto
