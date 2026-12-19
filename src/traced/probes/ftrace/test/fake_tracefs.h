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

#ifndef SRC_TRACED_PROBES_FTRACE_TEST_FAKE_TRACEFS_H_
#define SRC_TRACED_PROBES_FTRACE_TEST_FAKE_TRACEFS_H_

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "src/traced/probes/ftrace/tracefs.h"

namespace perfetto {

// An in-memory Tracefs for tests.
//
// Paths passed to the test-facing methods are relative to the tracefs root
// (e.g. "events/sched/sched_switch/format"), unless they start with '/'.
//
// It starts out with the control files of a freshly booted tracefs (see
// Files::Files()), but no events, which tests add with AddEvent(). Tests can
// change or remove any file with SetFile() and RemoveFile(). Like the kernel,
// writing to, appending to or clearing a file that doesn't exist fails.
//
// A few files have kernel-like semantics, where code under test depends on
// them:
// * events/GROUP/NAME/enable: writing "1"/"0" enables/disables the event.
// * set_event: lists the enabled events as "group:name" lines, in the order
//   they were enabled. Appending "group:name" or "!group:name" enables or
//   disables an event (whose directory must exist), truncating it disables
//   all events.
// * events/enable: writing "0" disables all events.
// * trace_clock: writing one of the listed clocks selects it, e.g. writing
//   "boot" to "[local] global boot" results in "local global [boot]".
class FakeTracefs : public Tracefs {
 public:
  // The files of a FakeTracefs. Separate from it so that tests can check them
  // after the FakeTracefs is gone, e.g. if it was owned by the code under
  // test. Paths are relative to the tracefs root unless they start with '/'.
  class Files {
   public:
    Files();
    ~Files();

    // Creates |path| or replaces its contents, without recording a write.
    // Setting an event's enable file or set_event (to "group:name" lines) also
    // enables or disables the events, so that both files stay consistent.
    void SetFile(const std::string& path, const std::string& contents);

    // Returns the contents of |path| as read by the code under test, or "" if
    // it doesn't exist.
    std::string GetFile(const std::string& path) const;

    bool HasFile(const std::string& path) const;
    void RemoveFile(const std::string& path);

    // Creates the files of the event GROUP/NAME: its "format" file with the
    // given contents and a disabled "enable" file.
    void AddEvent(const std::string& group,
                  const std::string& name,
                  const std::string& format = "");

    // Returns the writes, appends and clears attempted by the code under test
    // since the last call, e.g. "write tracing_on 1", "append set_event a:b",
    // "clear trace". For the rare tests that care about more than the end
    // state of the files.
    std::vector<std::string> TakeWrites();

    // File primitives for FakeTracefs.
    bool Read(const std::string& path, std::string* contents) const;
    bool Write(const std::string& path, const std::string& str);
    bool Append(const std::string& path, const std::string& str);
    bool Clear(const std::string& path);
    std::set<std::string> ListDirectories(const std::string& path) const;

   private:
    bool SetEventEnabled(const std::string& group_and_name, bool enabled);
    void DisableEnabledEvents();
    static bool SelectClock(std::string* trace_clock, const std::string& clock);

    std::map<std::string, std::string> files_;
    // Enabled events as "group:name", in the order they were enabled.
    std::vector<std::string> enabled_events_;
    std::vector<std::string> writes_;
  };

  explicit FakeTracefs(
      const std::string& root = "/root/",
      std::shared_ptr<Files> files = std::make_shared<Files>());
  ~FakeTracefs() override;

  FakeTracefs(const FakeTracefs&) = delete;
  FakeTracefs& operator=(const FakeTracefs&) = delete;
  FakeTracefs(FakeTracefs&&) = delete;
  FakeTracefs& operator=(FakeTracefs&&) = delete;

  const std::shared_ptr<Files>& files() const { return files_; }

  // Shorthands for files()->..., which also accept absolute paths below the
  // root.
  void SetFile(const std::string& path, const std::string& contents);
  std::string GetFile(const std::string& path) const;
  bool HasFile(const std::string& path) const;
  void RemoveFile(const std::string& path);
  void AddEvent(const std::string& group,
                const std::string& name,
                const std::string& format = "");
  std::vector<std::string> TakeWrites();

  void SetNumberOfCpus(size_t total, size_t online);

  // Tracefs implementation:
  size_t NumberOfCpus() const override;
  const std::set<std::string> GetEventNamesForGroup(
      const std::string& path) const override;
  // Returns /dev/null, as reading a pipe with no data does.
  base::ScopedFile OpenPipeForCpu(size_t cpu) override;

 protected:
  bool WriteToFile(const std::string& path, const std::string& str) override;
  bool AppendToFile(const std::string& path, const std::string& str) override;
  bool ClearFile(const std::string& path) override;
  bool IsFileWriteable(const std::string& path) override;
  bool IsFileReadable(const std::string& path) override;
  char ReadOneCharFromFile(const std::string& path) override;
  bool ReadFile(const std::string& path, std::string* str) const override;
  size_t NumberOfOnlineCpus() const override;

 private:
  // Converts an absolute or root-relative path into a path for Files.
  std::string ToFilesPath(const std::string& path) const;

  std::shared_ptr<Files> files_;
  size_t num_cpus_ = 1;
  size_t num_online_cpus_ = 1;
};

}  // namespace perfetto

#endif  // SRC_TRACED_PROBES_FTRACE_TEST_FAKE_TRACEFS_H_
