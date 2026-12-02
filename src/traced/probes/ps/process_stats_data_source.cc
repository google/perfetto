/*
 * Copyright (C) 2018 The Android Open Source Project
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

#include "src/traced/probes/ps/process_stats_data_source.h"

#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <optional>
#include <string_view>

#include "perfetto/base/task_runner.h"
#include "perfetto/base/time.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/metatrace.h"
#include "perfetto/ext/base/scoped_file.h"
#include "perfetto/ext/base/string_splitter.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/tracing/core/data_source_config.h"

#include "protos/perfetto/config/process_stats/process_stats_config.pbzero.h"
#include "protos/perfetto/trace/ps/process_stats.pbzero.h"
#include "protos/perfetto/trace/ps/process_tree.pbzero.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"

// The notion of PID in the Linux kernel is a bit confusing.
// - PID: is really the thread id (for the main thread: PID == TID).
// - TGID (thread group ID): is the Unix Process ID (the actual PID).
// - PID == TGID for the main thread: the TID of the main thread is also the PID
//   of the process.
// So, in this file, |pid| might refer to either a process id or a thread id.

// Dealing with PID reuse: the knowledge of which PIDs were already scraped is
// forgotten on every |ClearIncrementalState| if the trace config sets
// |incremental_state_config|. Additionally, there's a proactive invalidation
// whenever we see a task rename ftrace event, as that's a good signal that the
// /proc/pid/cmdline needs updating.
// TODO(rsavitski): consider invalidating on task creation or death ftrace
// events if available.
namespace perfetto {
namespace {

int32_t ReadNextNumericDir(DIR* dirp) {
  while (struct dirent* dir_ent = readdir(dirp)) {
    if (dir_ent->d_type != DT_DIR)
      continue;
    auto int_value = base::CStringToInt32(dir_ent->d_name);
    if (int_value)
      return *int_value;
  }
  return 0;
}

inline std::string_view TrimLeadingWs(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t'))
    sv.remove_prefix(1);
  return sv;
}

inline bool ConsumePrefix(std::string_view* sv, std::string_view prefix) {
  if (sv->size() < prefix.size() || sv->substr(0, prefix.size()) != prefix)
    return false;
  sv->remove_prefix(prefix.size());
  return true;
}

inline std::string_view NextLine(std::string_view* remaining) {
  size_t nl = remaining->find('\n');
  if (nl == std::string_view::npos) {
    std::string_view line = *remaining;
    *remaining = "";
    return line;
  }
  std::string_view line = remaining->substr(0, nl);
  remaining->remove_prefix(nl + 1);
  return line;
}

// Parses a leading base-10 integer after optional spaces/tabs, intentionally
// ignoring trailing suffixes such as "92 kB" or "1000 2000". Returns nullopt
// on missing digits or overflow.
template <typename T>
inline std::optional<T> ParseLeadingNumber(std::string_view sv) {
  sv = TrimLeadingWs(sv);
  T val = 0;
  auto res = std::from_chars(sv.data(), sv.data() + sv.size(), val, 10);
  if (res.ec != std::errc())
    return std::nullopt;
  return val;
}

// Parses out the thread IDs in each non-root PID namespace from the NSpid
// field value of /proc/tid/status. Returns true if there is at least one
// non-root PID namespace.
template <typename Callback>
bool ParseNamespacedTids(std::string_view nspid_line, Callback callback) {
  if (nspid_line.empty())
    return false;

  // First element is the root tid that we already know.
  size_t sep = nspid_line.find_first_of("\t ");
  if (sep == std::string_view::npos)
    return false;
  nspid_line.remove_prefix(sep);

  bool namespaced = false;
  while (!nspid_line.empty()) {
    nspid_line = TrimLeadingWs(nspid_line);
    if (nspid_line.empty())
      break;
    size_t tok_end = nspid_line.find_first_of("\t ");
    std::string_view tok = nspid_line.substr(0, tok_end);
    if (tok_end == std::string_view::npos) {
      nspid_line = "";
    } else {
      nspid_line.remove_prefix(tok_end);
    }
    std::optional<int32_t> nstid = base::StringViewToInt32(tok);
    PERFETTO_DCHECK(nstid.has_value());
    namespaced = true;
    callback(nstid.value_or(0));
  }
  return namespaced;
}

struct ProcessRuntimes {
  uint64_t utime = 0;
  uint64_t stime = 0;
  uint64_t starttime = 0;
};

std::optional<ProcessRuntimes> ParseProcessRuntimes(
    const std::string& proc_stat) {
  // /proc/pid/stat fields of interest, counting from 1:
  //  utime = 14
  //  stime = 15
  //  starttime = 22
  // sscanf format string below is formatted to 10 values per line.
  // clang-format off
  ProcessRuntimes ret = {};
  if (sscanf(proc_stat.c_str(),
             "%*d %*s %*c %*d %*d %*d %*d %*d %*u %*u "
             "%*u %*u %*u %" SCNu64 " %" SCNu64 " %*d %*d %*d %*d %*d "
             "%*d %" SCNu64 "",
             &ret.utime, &ret.stime, &ret.starttime) != 3) {
     PERFETTO_DLOG("empty or unexpected /proc/pid/stat contents");
     return std::nullopt;
   }
  // clang-format on
  int64_t tickrate = sysconf(_SC_CLK_TCK);
  if (tickrate <= 0)
    return std::nullopt;
  uint64_t ns_per_tick = 1'000'000'000ULL / static_cast<uint64_t>(tickrate);

  ret.utime *= ns_per_tick;
  ret.stime *= ns_per_tick;
  ret.starttime *= ns_per_tick;
  return ret;
}

}  // namespace

struct ProcessStatsDataSource::ParsedProcStatus {
  int32_t tgid = 0;
  int32_t pid = 0;
  int32_t ppid = 0;
  int32_t uid = 0;
  int32_t kthread = -1;
  std::string_view name = "";
  std::string_view nspid_line = "";
};

// static
ProcessStatsDataSource::ParsedProcStatus ProcessStatsDataSource::ScanProcStatus(
    const std::string& buf) {
  constexpr uint32_t kFoundName = 1u << 0;
  constexpr uint32_t kFoundNspid = 1u << 1;
  constexpr uint32_t kFoundTgid = 1u << 2;
  constexpr uint32_t kFoundPid = 1u << 3;
  constexpr uint32_t kFoundPpid = 1u << 4;
  constexpr uint32_t kFoundUid = 1u << 5;
  constexpr uint32_t kFoundKthread = 1u << 6;
  constexpr uint32_t kFoundCore = kFoundName | kFoundTgid | kFoundPid |
                                  kFoundPpid | kFoundUid | kFoundKthread;
  constexpr uint32_t kFoundAll = (1u << 7) - 1;

  ParsedProcStatus out;
  std::string_view remaining(buf);
  uint32_t found_mask = 0;

  // Scan /proc/<pid>/status once and stop early once all needed fields are
  // found.
  while (!remaining.empty() && found_mask != kFoundAll) {
    std::string_view line = NextLine(&remaining);
    if (line.size() < 4)
      continue;
    switch (line.front()) {
      case 'N':
        if (!(found_mask & kFoundName) && ConsumePrefix(&line, "Name:")) {
          out.name = TrimLeadingWs(line);
          found_mask |= kFoundName;
        } else if (!(found_mask & kFoundNspid) &&
                   ConsumePrefix(&line, "NSpid:")) {
          out.nspid_line = TrimLeadingWs(line);
          found_mask |= kFoundNspid;
        }
        break;
      case 'T':
        if (!(found_mask & kFoundTgid) && ConsumePrefix(&line, "Tgid:")) {
          out.tgid = ParseLeadingNumber<int32_t>(line).value_or(0);
          found_mask |= kFoundTgid;
        }
        break;
      case 'P':
        if (!(found_mask & kFoundPid) && ConsumePrefix(&line, "Pid:")) {
          out.pid = ParseLeadingNumber<int32_t>(line).value_or(0);
          found_mask |= kFoundPid;
        } else if (!(found_mask & kFoundPpid) &&
                   ConsumePrefix(&line, "PPid:")) {
          out.ppid = ParseLeadingNumber<int32_t>(line).value_or(0);
          found_mask |= kFoundPpid;
        }
        break;
      case 'U':
        if (!(found_mask & kFoundUid) && ConsumePrefix(&line, "Uid:")) {
          out.uid = ParseLeadingNumber<int32_t>(line).value_or(0);
          found_mask |= kFoundUid;
        }
        break;
      case 'K':
        if (!(found_mask & kFoundKthread) && ConsumePrefix(&line, "Kthread:")) {
          std::string_view kv = TrimLeadingWs(line);
          if (kv.size() == 1 && (kv.front() == '0' || kv.front() == '1'))
            out.kthread = kv.front() - '0';
          found_mask |= kFoundKthread;
        }
        break;
      default:
        break;
    }

    // On kernels without PID namespaces, NSpid: is absent. Once all core
    // fields are found, probe once for NSpid: instead of scanning the
    // remaining status lines one by one.
    if ((found_mask & kFoundCore) == kFoundCore &&
        !(found_mask & kFoundNspid)) {
      constexpr std::string_view kNsPidLinePrefix = "NSpid:";
      constexpr std::string_view kNsPidNewlinePrefix = "\nNSpid:";
      if (ConsumePrefix(&remaining, kNsPidLinePrefix)) {
        out.nspid_line = TrimLeadingWs(NextLine(&remaining));
      } else {
        size_t ns_pos = remaining.find(kNsPidNewlinePrefix);
        if (ns_pos != std::string_view::npos) {
          remaining.remove_prefix(ns_pos + kNsPidNewlinePrefix.size());
          out.nspid_line = TrimLeadingWs(NextLine(&remaining));
        }
      }
      break;
    }
  }
  return out;
}

// static
ProcessStatsDataSource::ParsedProcStatus
ProcessStatsDataSource::ScanThreadStatus(const std::string& buf,
                                         bool need_name,
                                         bool need_nspid) {
  ParsedProcStatus out;
  std::string_view remaining(buf);
  bool found_name = !need_name;
  bool found_nspid = !need_nspid;

  while (!remaining.empty() && (!found_name || !found_nspid)) {
    std::string_view line = NextLine(&remaining);
    if (line.empty() || line.front() != 'N')
      continue;
    if (!found_name && ConsumePrefix(&line, "Name:")) {
      out.name = TrimLeadingWs(line);
      found_name = true;
    } else if (!found_nspid && ConsumePrefix(&line, "NSpid:")) {
      out.nspid_line = TrimLeadingWs(line);
      found_nspid = true;
    }
  }
  return out;
}

// static
const ProbesDataSource::Descriptor ProcessStatsDataSource::descriptor = {
    /*name*/ "linux.process_stats",
    /*flags*/ Descriptor::kHandlesIncrementalState,
    /*fill_descriptor_func*/ nullptr,
};

ProcessStatsDataSource::ProcessStatsDataSource(
    base::TaskRunner* task_runner,
    TracingSessionID session_id,
    std::unique_ptr<TraceWriter> writer,
    const DataSourceConfig& ds_config)
    : ProbesDataSource(session_id, &descriptor),
      task_runner_(task_runner),
      writer_(std::move(writer)),
      weak_factory_(this) {
  using protos::pbzero::ProcessStatsConfig;
  ProcessStatsConfig::Decoder cfg(ds_config.process_stats_config_raw());
  record_thread_names_ = cfg.record_thread_names();
  dump_all_procs_on_start_ = cfg.scan_all_processes_on_start();
  resolve_process_fds_ = cfg.resolve_process_fds();
  scan_smaps_rollup_ = cfg.scan_smaps_rollup();
  record_process_age_ = cfg.record_process_age();
  record_process_runtime_ = cfg.record_process_runtime();
  record_process_dmabuf_rss_ = cfg.record_process_dmabuf_rss();
  skip_main_thread_message_ = cfg.skip_main_thread_message();

  enable_on_demand_dumps_ = true;
  for (auto quirk = cfg.quirks(); quirk; ++quirk) {
    if (*quirk == ProcessStatsConfig::DISABLE_ON_DEMAND)
      enable_on_demand_dumps_ = false;
  }

  poll_period_ms_ = cfg.proc_stats_poll_ms();
  if (poll_period_ms_ > 0 && poll_period_ms_ < 100) {
    PERFETTO_ILOG("proc_stats_poll_ms %" PRIu32
                  " is less than minimum of 100ms. Increasing to 100ms.",
                  poll_period_ms_);
    poll_period_ms_ = 100;
  }

  if (poll_period_ms_ > 0) {
    auto proc_stats_ttl_ms = cfg.proc_stats_cache_ttl_ms();
    process_stats_cache_ttl_ticks_ =
        std::max(proc_stats_ttl_ms / poll_period_ms_, 1u);
  }
}

ProcessStatsDataSource::~ProcessStatsDataSource() = default;

void ProcessStatsDataSource::Start() {
  if (dump_all_procs_on_start_) {
    WriteAllProcesses();
  }

  if (poll_period_ms_) {
    auto weak_this = GetWeakPtr();
    task_runner_->PostTask(std::bind(&ProcessStatsDataSource::Tick, weak_this));
  }
}

base::WeakPtr<ProcessStatsDataSource> ProcessStatsDataSource::GetWeakPtr()
    const {
  return weak_factory_.GetWeakPtr();
}

void ProcessStatsDataSource::WriteAllProcesses() {
  PERFETTO_METATRACE_SCOPED(TAG_PROC_POLLERS, PS_WRITE_ALL_PROCESSES);
  PERFETTO_DCHECK(!cur_ps_tree_);

  CacheProcFsScanStartTimestamp();

  base::ScopedDir proc_dir = OpenProcDir();
  if (!proc_dir)
    return;
  base::FlatSet<int32_t> pids;
  while (int32_t pid = ReadNextNumericDir(*proc_dir)) {
    ReadProcPidFile(pid, "status", &tgid_status_buf_);
    if (tgid_status_buf_.empty())
      continue;
    ParsedProcStatus parsed = ScanProcStatus(tgid_status_buf_);
    bool namespaced_process = WriteProcess(pid, parsed);

    base::StackString<256> task_path("%s/%" PRId32 "/task", GetProcMountpoint(),
                                     pid);
    base::ScopedDir task_dir(opendir(task_path.c_str()));
    if (!task_dir)
      continue;

    while (int32_t tid = ReadNextNumericDir(*task_dir)) {
      if (tid == pid)
        continue;
      if (record_thread_names_ || namespaced_process) {
        ReadProcPidFile(tid, "status", &tid_status_buf_);
        WriteDetailedThread(
            tid, pid,
            ScanThreadStatus(tid_status_buf_, record_thread_names_,
                             namespaced_process));
      } else {
        WriteThread(tid, pid);
      }
    }

    pids.insert(pid);
  }
  FinalizeCurPacket();

  // Also collect any fds open when starting up (niche option).
  for (const auto pid : pids) {
    cur_ps_stats_process_ = nullptr;
    WriteFds(pid);
  }
  FinalizeCurPacket();
}

void ProcessStatsDataSource::OnPids(const base::FlatSet<int32_t>& pids) {
  if (!enable_on_demand_dumps_)
    return;
  WriteProcessTree(pids);
}

void ProcessStatsDataSource::WriteProcessTree(
    const base::FlatSet<int32_t>& pids) {
  PERFETTO_METATRACE_SCOPED(TAG_PROC_POLLERS, PS_ON_PIDS);
  PERFETTO_DCHECK(!cur_ps_tree_);
  int pids_scanned = 0;
  for (int32_t pid : pids) {
    if (seen_pids_.count(pid) || pid == 0)
      continue;
    WriteProcessOrThread(pid);
    pids_scanned++;
  }
  FinalizeCurPacket();
  PERFETTO_METATRACE_COUNTER(TAG_PROC_POLLERS, PS_PIDS_SCANNED, pids_scanned);
}

void ProcessStatsDataSource::OnRenamePids(const base::FlatSet<int32_t>& pids) {
  PERFETTO_METATRACE_SCOPED(TAG_PROC_POLLERS, PS_ON_RENAME_PIDS);
  if (!enable_on_demand_dumps_)
    return;
  PERFETTO_DCHECK(!cur_ps_tree_);
  for (int32_t pid : pids)
    seen_pids_.erase(pid);
}

void ProcessStatsDataSource::OnFds(
    const base::FlatSet<std::pair<pid_t, uint64_t>>& fds) {
  if (!resolve_process_fds_)
    return;

  pid_t last_pid = 0;
  for (const auto& tid_fd : fds) {
    const auto tid = tid_fd.first;
    const auto fd = tid_fd.second;

    auto it = seen_pids_.find(tid);
    if (it == seen_pids_.end()) {
      // TID is not known yet, skip resolving the fd and let the
      // periodic stats scanner resolve the fd together with its TID later
      continue;
    }
    const auto pid = it->tgid;

    if (last_pid != pid) {
      cur_ps_stats_process_ = nullptr;
      last_pid = pid;
    }
    WriteSingleFd(pid, fd);
  }
  FinalizeCurPacket();
}

void ProcessStatsDataSource::Flush(FlushRequestID,
                                   std::function<void()> callback) {
  // We shouldn't get this in the middle of WriteAllProcesses() or OnPids().
  PERFETTO_DCHECK(!cur_ps_tree_);
  PERFETTO_DCHECK(!cur_ps_stats_);
  PERFETTO_DCHECK(!cur_ps_stats_process_);
  writer_->Flush(callback);
}

void ProcessStatsDataSource::WriteProcessOrThread(int32_t pid) {
  // In case we're called from outside WriteAllProcesses()
  CacheProcFsScanStartTimestamp();

  ReadProcPidFile(pid, "status", &tid_status_buf_);
  if (tid_status_buf_.empty())
    return;
  ParsedProcStatus parsed = ScanProcStatus(tid_status_buf_);
  int32_t tgid = parsed.tgid;
  int32_t tid = parsed.pid;
  if (tgid <= 0 || tid <= 0)
    return;

  if (!seen_pids_.count(tgid)) {
    ParsedProcStatus tgid_parsed = parsed;
    bool have_tgid_status = true;
    if (tgid != tid) {
      // Read the status file if |pid| is a non-main thread.
      ReadProcPidFile(tgid, "status", &tgid_status_buf_);
      have_tgid_status = !tgid_status_buf_.empty();
      if (have_tgid_status)
        tgid_parsed = ScanProcStatus(tgid_status_buf_);
    }
    if (have_tgid_status) {
      WriteProcess(tgid, tgid_parsed);
    }
  }
  if (pid != tgid) {
    PERFETTO_DCHECK(!seen_pids_.count(pid));
    WriteDetailedThread(pid, tgid, parsed);
  }
}

// Returns true if the process is within a PID namespace.
bool ProcessStatsDataSource::WriteProcess(int32_t pid,
                                          const ParsedProcStatus& parsed) {
  PERFETTO_DCHECK(parsed.pid == pid);

  // pid might've been reused for a non-main thread before our procfs read
  if (PERFETTO_UNLIKELY(pid != parsed.tgid))
    return false;

  std::optional<ProcessRuntimes> times;
  if (record_process_age_) {
    ReadProcPidFile(pid, "stat", &aux_buf_);
    if (!aux_buf_.empty()) {
      times = ParseProcessRuntimes(aux_buf_);
    }
  }

  protos::pbzero::ProcessTree::Process* proc =
      GetOrCreatePsTree()->add_processes();
  proc->set_pid(pid);
  proc->set_ppid(parsed.ppid);
  // Uid will have multiple entries, only return first (real uid).
  proc->set_uid(parsed.uid);
  bool namespaced = ParseNamespacedTids(
      parsed.nspid_line, [proc](int32_t nspid) { proc->add_nspid(nspid); });

  ReadProcPidFile(pid, "cmdline", &aux_buf_);
  if (!aux_buf_.empty()) {
    if (aux_buf_.back() != '\0') {
      // Some kernels can miss the NUL terminator due to a bug. b/147438623.
      aux_buf_.push_back('\0');
    }
    for (base::StringSplitter ss(aux_buf_.data(), aux_buf_.size(), '\0');
         ss.Next();) {
      proc->add_cmdline(ss.cur_token());
    }
  } else {
    // Nothing in cmdline so use the thread name instead (which is == "comm").
    // This comes up at least for zombies and kthreads.
    proc->add_cmdline(parsed.name.data(), parsed.name.size());
    proc->set_cmdline_is_comm(true);
  }

  if (times.has_value()) {
    proc->set_process_start_from_boot(times->starttime);
  }

  // Linux v6.4 and onwards has an explicit field for whether this is a kthread.
  if (parsed.kthread == 0 || parsed.kthread == 1) {
    proc->set_is_kthread(parsed.kthread);
  }

  // perfetto v58+: explicit message for the main thread, instead of it being
  // implied by the process message. Makes sure that comm and nstid are recorded
  // if requested.
  if (!skip_main_thread_message_) {
    WriteDetailedThread(pid, pid, parsed);
  }

  seen_pids_.insert({pid, pid});
  return namespaced;
}

void ProcessStatsDataSource::WriteThread(int32_t tid, int32_t tgid) {
  auto* thread = GetOrCreatePsTree()->add_threads();
  thread->set_tid(tid);
  thread->set_tgid(tgid);
  seen_pids_.insert({tid, tgid});
}

// Emit thread proto that requires /proc/tid/status contents. May also be called
// from places where the proc status contents are already available, but might
// end up unused.
void ProcessStatsDataSource::WriteDetailedThread(
    int32_t tid,
    int32_t tgid,
    const ParsedProcStatus& parsed) {
  auto* thread = GetOrCreatePsTree()->add_threads();
  thread->set_tid(tid);
  thread->set_tgid(tgid);

  ParseNamespacedTids(parsed.nspid_line,
                      [thread](int32_t nstid) { thread->add_nstid(nstid); });

  if (record_thread_names_) {
    thread->set_name(parsed.name.data(), parsed.name.size());
  }
  seen_pids_.insert({tid, tgid});
}

const char* ProcessStatsDataSource::GetProcMountpoint() {
  static constexpr char kDefaultProcMountpoint[] = "/proc";
  return kDefaultProcMountpoint;
}

base::ScopedDir ProcessStatsDataSource::OpenProcDir() {
  base::ScopedDir proc_dir(opendir(GetProcMountpoint()));
  if (!proc_dir)
    PERFETTO_PLOG("Failed to opendir(%s)", GetProcMountpoint());
  return proc_dir;
}

void ProcessStatsDataSource::ReadProcPidFile(int32_t pid,
                                             const char* file,
                                             std::string* out) {
  constexpr size_t kMaxRetainedBufCapacity = 64 * 1024;
  if (out->capacity() > kMaxRetainedBufCapacity)
    std::string().swap(*out);
  out->clear();
  base::StackString<256> path("%s/%" PRId32 "/%s", GetProcMountpoint(), pid,
                              file);
  base::ScopedFile fd(open(path.c_str(), O_RDONLY | O_CLOEXEC));
  if (!fd)
    return;
  if (out->capacity() < 4096)
    out->reserve(4096);
  // Read in 4KB chunks without fstat() since procfs files report st_size == 0.
  char tmp[4096];
  for (;;) {
    ssize_t r = base::Read(*fd, tmp, sizeof(tmp));
    if (r <= 0) {
      if (r < 0)
        out->clear();
      break;
    }
    out->append(tmp, static_cast<size_t>(r));
  }
}

void ProcessStatsDataSource::StartNewPacketIfNeeded() {
  if (cur_packet_)
    return;
  cur_packet_ = writer_->NewTracePacket();
  cur_packet_->set_timestamp(CacheProcFsScanStartTimestamp());

  if (did_clear_incremental_state_) {
    cur_packet_->set_incremental_state_cleared(true);
    did_clear_incremental_state_ = false;
  }
}

protos::pbzero::ProcessTree* ProcessStatsDataSource::GetOrCreatePsTree() {
  StartNewPacketIfNeeded();
  if (!cur_ps_tree_)
    cur_ps_tree_ = cur_packet_->set_process_tree();
  cur_ps_stats_ = nullptr;
  cur_ps_stats_process_ = nullptr;
  return cur_ps_tree_;
}

protos::pbzero::ProcessStats* ProcessStatsDataSource::GetOrCreateStats() {
  StartNewPacketIfNeeded();
  if (!cur_ps_stats_)
    cur_ps_stats_ = cur_packet_->set_process_stats();
  cur_ps_tree_ = nullptr;
  cur_ps_stats_process_ = nullptr;
  return cur_ps_stats_;
}

protos::pbzero::ProcessStats_Process*
ProcessStatsDataSource::GetOrCreateStatsProcess(int32_t pid) {
  if (cur_ps_stats_process_)
    return cur_ps_stats_process_;
  cur_ps_stats_process_ = GetOrCreateStats()->add_processes();
  cur_ps_stats_process_->set_pid(pid);
  return cur_ps_stats_process_;
}

void ProcessStatsDataSource::FinalizeCurPacket() {
  PERFETTO_DCHECK(!cur_ps_tree_ || cur_packet_);
  PERFETTO_DCHECK(!cur_ps_stats_ || cur_packet_);
  uint64_t now = static_cast<uint64_t>(base::GetBootTimeNs().count());
  if (cur_ps_tree_) {
    cur_ps_tree_->set_collection_end_timestamp(now);
    cur_ps_tree_ = nullptr;
  }
  if (cur_ps_stats_) {
    cur_ps_stats_->set_collection_end_timestamp(now);
    cur_ps_stats_ = nullptr;
  }
  cur_ps_stats_process_ = nullptr;
  cur_procfs_scan_start_timestamp_ = 0;
  cur_packet_ = TraceWriter::TracePacketHandle{};
}

// static
void ProcessStatsDataSource::Tick(
    base::WeakPtr<ProcessStatsDataSource> weak_this) {
  if (!weak_this)
    return;
  ProcessStatsDataSource& thiz = *weak_this;
  uint32_t period_ms = thiz.poll_period_ms_;
  uint32_t delay_ms =
      period_ms -
      static_cast<uint32_t>(base::GetWallTimeMs().count() % period_ms);
  thiz.task_runner_->PostDelayedTask(
      std::bind(&ProcessStatsDataSource::Tick, weak_this), delay_ms);
  thiz.WriteAllProcessStats();

  // We clear the cache every process_stats_cache_ttl_ticks_ ticks.
  if (++thiz.cache_ticks_ == thiz.process_stats_cache_ttl_ticks_) {
    thiz.cache_ticks_ = 0;
    thiz.process_stats_cache_.clear();
  }
}

void ProcessStatsDataSource::WriteAllProcessStats() {
  CacheProcFsScanStartTimestamp();
  PERFETTO_METATRACE_SCOPED(TAG_PROC_POLLERS, PS_WRITE_ALL_PROCESS_STATS);
  base::ScopedDir proc_dir = OpenProcDir();
  if (!proc_dir)
    return;
  base::FlatSet<int32_t> pids;
  while (int32_t pid = ReadNextNumericDir(*proc_dir)) {
    cur_ps_stats_process_ = nullptr;
    uint32_t pid_u = static_cast<uint32_t>(pid);

    // optional /proc/pid/stat fields
    if (record_process_runtime_) {
      ReadProcPidFile(pid, "stat", &aux_buf_);
      if (WriteProcessRuntimes(pid, aux_buf_)) {
        pids.insert(pid);
      }
    }

    // memory counters
    if (skip_mem_for_pids_.size() > pid_u && skip_mem_for_pids_[pid_u])
      continue;

    ReadProcPidFile(pid, "status", &tid_status_buf_);
    if (tid_status_buf_.empty())
      continue;

    if (record_process_dmabuf_rss_) {
      ReadProcPidFile(pid, "dmabuf_rss", &aux_buf_);
      if (!aux_buf_.empty()) {
        CachedProcessStats& cached = process_stats_cache_[pid];
        uint32_t counter = static_cast<uint32_t>(
            ParseLeadingNumber<uint64_t>(aux_buf_).value_or(0) / 1024);
        if (counter != cached.dmabuf_rss_kb) {
          GetOrCreateStatsProcess(pid)->set_dmabuf_rss_kb(counter);
          cached.dmabuf_rss_kb = counter;
        }
      }
    }

    if (scan_smaps_rollup_) {
      ReadProcPidFile(pid, "smaps_rollup", &aux_buf_);
      tid_status_buf_.append(aux_buf_);
    }

    if (!WriteMemCounters(pid, tid_status_buf_)) {
      // If WriteMemCounters() fails the pid is very likely a kernel thread
      // that has a valid /proc/[pid]/status but no memory values. In this
      // case avoid keep polling it over and over.
      if (skip_mem_for_pids_.size() <= pid_u)
        skip_mem_for_pids_.resize(pid_u + 1);
      skip_mem_for_pids_[pid_u] = true;
      continue;
    }

    ReadProcPidFile(pid, "oom_score_adj", &aux_buf_);
    if (!aux_buf_.empty()) {
      CachedProcessStats& cached = process_stats_cache_[pid];
      int32_t counter = ParseLeadingNumber<int32_t>(aux_buf_).value_or(0);
      if (counter != cached.oom_score_adj) {
        GetOrCreateStatsProcess(pid)->set_oom_score_adj(counter);
        cached.oom_score_adj = counter;
      }
    }

    // Ensure we write data on any fds not seen before (niche option).
    WriteFds(pid);

    pids.insert(pid);
  }
  FinalizeCurPacket();

  // Ensure that we write once long-term process info (e.g., name) for new pids
  // that we haven't seen before.
  WriteProcessTree(pids);
}

bool ProcessStatsDataSource::WriteProcessRuntimes(
    int32_t pid,
    const std::string& proc_stat) {
  std::optional<ProcessRuntimes> times = ParseProcessRuntimes(proc_stat);
  if (!times.has_value())
    return false;

  CachedProcessStats& cached = process_stats_cache_[pid];
  if (times->utime != cached.runtime_user_mode_ns) {
    GetOrCreateStatsProcess(pid)->set_runtime_user_mode(times->utime);
    cached.runtime_user_mode_ns = times->utime;
  }
  if (times->stime != cached.runtime_kernel_mode_ns) {
    GetOrCreateStatsProcess(pid)->set_runtime_kernel_mode(times->stime);
    cached.runtime_kernel_mode_ns = times->stime;
  }
  return true;
}

// Returns true if the stats for the given |pid| have been written, false it
// it failed (e.g., |pid| was a kernel thread and, as such, didn't report any
// memory counters).
bool ProcessStatsDataSource::WriteMemCounters(int32_t pid,
                                              const std::string& proc_status) {
  bool proc_status_has_mem_counters = false;
  CachedProcessStats& cached = process_stats_cache_[pid];

  // Parse /proc/[pid]/status, which looks like this:
  // Name:   cat
  // Umask:  0027
  // State:  R (running)
  // FDSize: 256
  // Groups: 4 20 24 46 997
  // VmPeak:     5992 kB
  // VmSize:     5992 kB
  // VmLck:         0 kB
  // ...
  using PsProc = protos::pbzero::ProcessStats_Process;
  auto update_counter = [&](std::string_view val, uint32_t* cached_val,
                            void (PsProc::*setter)(uint64_t)) {
    uint32_t counter = ParseLeadingNumber<uint32_t>(val).value_or(0u);
    if (counter != *cached_val) {
      (GetOrCreateStatsProcess(pid)->*setter)(counter);
      *cached_val = counter;
    }
  };

  std::string_view remaining(proc_status);
  while (!remaining.empty()) {
    std::string_view line = NextLine(&remaining);
    if (line.size() < 4)
      continue;
    char c0 = line.front();
    if (c0 != 'V' && c0 != 'R' && c0 != 'P' && c0 != 'S')
      continue;
    size_t colon = line.find(':');
    if (colon == std::string_view::npos)
      continue;
    std::string_view key = line.substr(0, colon);
    std::string_view val = line.substr(colon + 1);

    switch (c0) {
      case 'V':
        if (key == "VmSize") {
          // Assume that if we see VmSize we'll see also the others.
          proc_status_has_mem_counters = true;
          update_counter(val, &cached.vm_size_kb, &PsProc::set_vm_size_kb);
        } else if (key == "VmLck") {
          update_counter(val, &cached.vm_locked_kb, &PsProc::set_vm_locked_kb);
        } else if (key == "VmHWM") {
          update_counter(val, &cached.vm_hvm_kb, &PsProc::set_vm_hwm_kb);
        } else if (key == "VmRSS") {
          update_counter(val, &cached.vm_rss_kb, &PsProc::set_vm_rss_kb);
        } else if (key == "VmSwap") {
          update_counter(val, &cached.vm_swap_kb, &PsProc::set_vm_swap_kb);
        }
        break;
      case 'R':
        if (key == "RssAnon") {
          update_counter(val, &cached.rss_anon_kb, &PsProc::set_rss_anon_kb);
        } else if (key == "RssFile") {
          update_counter(val, &cached.rss_file_kb, &PsProc::set_rss_file_kb);
        } else if (key == "RssShmem") {
          update_counter(val, &cached.rss_shmem_kb, &PsProc::set_rss_shmem_kb);
        } else if (key == "Rss") {
          // The entries below come from smaps_rollup, WriteAllProcessStats
          // merges everything into the same buffer for convenience.
          update_counter(val, &cached.smr_rss_kb, &PsProc::set_smr_rss_kb);
        }
        break;
      case 'P':
        if (key == "Pss") {
          update_counter(val, &cached.smr_pss_kb, &PsProc::set_smr_pss_kb);
        } else if (key == "Pss_Anon") {
          update_counter(val, &cached.smr_pss_anon_kb,
                         &PsProc::set_smr_pss_anon_kb);
        } else if (key == "Pss_File") {
          update_counter(val, &cached.smr_pss_file_kb,
                         &PsProc::set_smr_pss_file_kb);
        } else if (key == "Pss_Shmem") {
          update_counter(val, &cached.smr_pss_shmem_kb,
                         &PsProc::set_smr_pss_shmem_kb);
        }
        break;
      case 'S':
        if (key == "SwapPss") {
          update_counter(val, &cached.smr_swap_pss_kb,
                         &PsProc::set_smr_swap_pss_kb);
        }
        break;
      default:
        break;
    }
  }
  return proc_status_has_mem_counters;
}

void ProcessStatsDataSource::WriteFds(int32_t pid) {
  if (!resolve_process_fds_) {
    return;
  }

  base::StackString<256> path("%s/%" PRId32 "/fd", GetProcMountpoint(), pid);
  base::ScopedDir proc_dir(opendir(path.c_str()));
  if (!proc_dir) {
    PERFETTO_DPLOG("Failed to opendir(%s)", path.c_str());
    return;
  }
  while (struct dirent* dir_ent = readdir(*proc_dir)) {
    if (dir_ent->d_type != DT_LNK)
      continue;
    auto fd = base::CStringToUInt64(dir_ent->d_name);
    if (fd)
      WriteSingleFd(pid, *fd);
  }
}

void ProcessStatsDataSource::WriteSingleFd(int32_t pid, uint64_t fd) {
  CachedProcessStats& cached = process_stats_cache_[pid];
  if (cached.seen_fds.count(fd)) {
    return;
  }

  base::StackString<128> proc_fd("%s/%" PRId32 "/fd/%" PRIu64,
                                 GetProcMountpoint(), pid, fd);
  std::array<char, 256> path;
  ssize_t actual = readlink(proc_fd.c_str(), path.data(), path.size());
  if (actual >= 0) {
    auto* fd_info = GetOrCreateStatsProcess(pid)->add_fds();
    fd_info->set_fd(fd);
    fd_info->set_path(path.data(), static_cast<size_t>(actual));
    cached.seen_fds.insert(fd);
  } else if (ENOENT != errno) {
    PERFETTO_DPLOG("Failed to readlink '%s'", proc_fd.c_str());
  }
}

uint64_t ProcessStatsDataSource::CacheProcFsScanStartTimestamp() {
  if (!cur_procfs_scan_start_timestamp_)
    cur_procfs_scan_start_timestamp_ =
        static_cast<uint64_t>(base::GetBootTimeNs().count());
  return cur_procfs_scan_start_timestamp_;
}

void ProcessStatsDataSource::ClearIncrementalState() {
  PERFETTO_DLOG("ProcessStatsDataSource clearing incremental state.");
  seen_pids_.clear();
  skip_mem_for_pids_.clear();

  cache_ticks_ = 0;
  process_stats_cache_.clear();

  // Set the relevant flag in the next packet.
  did_clear_incremental_state_ = true;
}

}  // namespace perfetto
