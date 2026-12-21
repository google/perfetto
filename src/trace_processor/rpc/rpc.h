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

#ifndef SRC_TRACE_PROCESSOR_RPC_RPC_H_
#define SRC_TRACE_PROCESSOR_RPC_RPC_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/thread_checker.h"
#include "perfetto/ext/protozero/proto_ring_buffer.h"
#include "perfetto/protozero/field.h"
#include "perfetto/trace_processor/basic_types.h"
#include "perfetto/trace_processor/summarizer.h"
#include "perfetto/trace_processor/trace_processor.h"
#include "protos/perfetto/trace_processor/trace_processor.pbzero.h"

namespace perfetto {

namespace base {
class TaskRunner;
}  // namespace base

namespace protos::pbzero {
class ComputeMetricResult;
class DisableAndReadMetatraceResult;
}  // namespace protos::pbzero

namespace trace_processor {

class Iterator;
class RpcExecutor;

// This class handles the binary {,un}marshalling for the Trace Processor RPC
// API (see protos/perfetto/trace_processor/trace_processor.proto).
// This is to deal with cases where the client of the trace processor is not
// some in-process C++ code but a remote process:
// There are two use cases of this:
//   1. The JS<>WASM interop for the web-based UI.
//   2. The HTTP RPC mode of trace_processor_shell that allows the UI to talk
//      to a native trace processor instead of the bundled WASM one.
// This class has (a subset of) the same methods of the public TraceProcessor
// interface, but the methods just take and return proto-encoded binary buffers.
// This class does NOT define how the transport works (e.g. HTTP vs WASM interop
// calls), it just deals with {,un}marshalling.
// This class internally creates and owns a TraceProcessor instance, which
// lifetime is tied to the lifetime of the Rpc instance.
class Rpc {
 public:
  // The unique_ptr argument is optional. If non-null it will adopt the passed
  // instance and allow to directly query that. If null, a new instanace will be
  // created internally by calling Parse().
  explicit Rpc(std::unique_ptr<TraceProcessor>,
               bool has_preloaded_eof,
               Config default_config,
               TraceProcessor::PlatformInterface* platform,
               std::function<void(TraceProcessor*)> on_trace_processor_created);
  Rpc();
  ~Rpc();

  // 1. TraceProcessor byte-pipe RPC interface.
  // This is a bidirectional channel with a remote TraceProcessor instance. All
  // it needs is a byte-oriented pipe (e.g., a TCP socket, a pipe(2) between two
  // processes or a postmessage channel in the JS+Wasm case). The messages
  // exchanged on these pipes are TraceProcessorRpc protos (defined in
  // trace_processor.proto). This has been introduced in Perfetto v15.

  // The size argument is a uint32_t and not size_t to avoid ABI mismatches
  // with Wasm, where size_t = uint32_t.
  // (nullptr, 0) has the semantic of "close the channel" and is issued when an
  // unrecoverable wire-protocol framing error is detected.
  using RpcResponseFunction =
      std::function<void(const void* /*data*/, uint32_t /*len*/)>;

  class Stream;
  class Outbox;

  // One piece of a stream's work, in the order the stream produced it.
  struct StreamItem {
    enum class Kind {
      // A request to run.
      kMessage,
      // The stream's bytes stopped parsing: report it, then close.
      kFramingError,
      // The responses to one EndRequest() are all sent (|request_done_fn|).
      kRequestDone,
      // Only for RpcExecutor: the stream's last item (RpcExecutor::Release()).
      kRelease,
    };
    Kind kind = Kind::kMessage;
    Stream* stream = nullptr;
    protozero::ProtoRingBuffer::Message message;  // Only for kMessage.
  };

  // Where a stream's items go. Rpc's own dispatcher runs each one at once, on
  // the thread dispatching it; an RpcExecutor queues them for its execution
  // thread.
  class Dispatcher {
   public:
    virtual ~Dispatcher();
    virtual void Dispatch(StreamItem) = 0;
  };

  // A reservation inside a Stream's tokenizer to read into. Must be consumed
  // exactly once: EndRequest() reports how many bytes were written,
  // dispatches whatever messages completed and then marks the end of their
  // responses; AbortRequest() discards it; dropping one fails a CHECK.
  class RequestHandle {
   public:
    RequestHandle() = default;
    ~RequestHandle();

    RequestHandle(RequestHandle&&) noexcept;
    RequestHandle& operator=(RequestHandle&&) noexcept;
    RequestHandle(const RequestHandle&) = delete;
    RequestHandle& operator=(const RequestHandle&) = delete;

    uint8_t* data() const { return write_.data(); }
    size_t size() const { return write_.size(); }

    void EndRequest(size_t size_written);
    void AbortRequest();

    // False once consumed or moved from.
    explicit operator bool() const { return stream_ != nullptr; }

   private:
    friend class Stream;
    RequestHandle(Stream* stream, protozero::ProtoRingBuffer::WriteHandle write)
        : stream_(stream), write_(std::move(write)) {}

    Stream* stream_ = nullptr;
    protozero::ProtoRingBuffer::WriteHandle write_;
  };

  // One byte-pipe: an HTTP connection, a websocket, a unix socket, or the one
  // postmessage channel in the Wasm case. A transport that serves several
  // peers at once owns a Stream per peer.
  //
  // A Stream owns only the framing state: the tokenizer holding a message that
  // arrived in pieces. Interleaving the bytes of two peers into one tokenizer
  // corrupts both, hence one per connection.
  //
  // The message sequence ids stay on Rpc and shared: a second peer numbering
  // from its own 0 breaks the sequence, which is how two clients on one
  // TraceProcessor (e.g. two UI tabs on the same --httpd instance) are
  // detected and told so.
  class Stream {
   public:
    // |rpc| must outlive this. |response_fn| writes this stream's responses,
    // possibly several times for a single request.
    //
    // Without |task_runner|, whoever sends a response writes it inline, before
    // the send returns.
    //
    // With |task_runner|, which must outlive this, the thread running it (the
    // transport thread) owns the stream: it creates, disconnects and destroys
    // it, and it alone calls |response_fn| and |request_done_fn|. Other
    // threads send the responses, through a one-slot outbox: a send waits
    // while the previous response is still in it, and the transport thread
    // takes the responses out and writes them in order. Destroy the stream
    // only once no other thread can send to it.
    //
    // |request_done_fn|, if set, runs after the responses to the messages that
    // each EndRequest() completed, in order with them and on the same thread.
    //
    // |dispatcher|, if set, which must outlive this, receives the items this
    // stream cuts from its bytes, in order. Without it, they run inline, on
    // the thread ending the request. A server's RpcExecutor runs them on its
    // execution thread, which then sends their responses: pass |task_runner|
    // too, unless that thread may write itself.
    Stream(Rpc& rpc,
           RpcResponseFunction response_fn,
           base::TaskRunner* task_runner = nullptr,
           std::function<void()> request_done_fn = {},
           Dispatcher* dispatcher = nullptr);
    ~Stream();

    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;

    // Pushes data received on this pipe into the parser. Inbound messages are
    // tokenized and turned into TraceProcessor method invocations. The bytes
    // do not need to be a whole TraceProcessorRpc message: they can be a
    // portion of it or a union of >1 messages, as long as the stream sees the
    // peer's bytes in order and without gaps.
    PERFETTO_WARN_UNUSED_RESULT RequestHandle BeginRequest(size_t size);

    // For the transport thread, when the connection goes away. With a task
    // runner, it drops the response waiting in the outbox, wakes a sender
    // waiting for room, and drops anything sent afterwards: once it returns,
    // |response_fn| and |request_done_fn| are never called again. It doesn't
    // wait for a sender to leave: one it just woke, or one about to send,
    // still touches the stream. So destroying the stream must still wait until
    // no other thread can send to it. Without a task runner, it does nothing.
    void Disconnect();

   private:
    friend class Rpc;
    friend class RequestHandle;

    // Ends a request: closes its reservation, dispatches the messages it
    // completed, and then marks the end of their responses.
    void EndRequest();
    // Closes the reservation, so that BeginRequest() can open the next one.
    // Shared by EndRequest() and AbortRequest(): an aborted request
    // dispatches nothing, and doesn't end the responses.
    void CloseReservation();

    Rpc& rpc_;
    // Where this stream's items go: |dispatcher|, or Rpc's inline one.
    Dispatcher* const dispatcher_;
    // Whether to dispatch a kRequestDone after each EndRequest().
    const bool has_request_done_;
    std::unique_ptr<Outbox> outbox_;
    protozero::ProtoRingBuffer rxbuf_;
    // A reservation is open: from BeginRequest() to EndRequest() or
    // AbortRequest().
    bool reservation_open_ = false;
  };

  // 2. TraceProcessor legacy RPC endpoints.
  // The methods below are exposed for the old RPC interfaces, where each RPC
  // implementation deals with the method demuxing: (i) wasm_bridge.cc has one
  // exported C function per method (going away soon); (ii) httpd.cc has one
  // REST endpoint per method. Over time this turned out to have too much
  // duplicated boilerplate and we moved to the byte-pipe model above.
  // We still keep these endpoints around, because httpd.cc still  exposes the
  // individual REST endpoints to legacy clients (TP's Python API). The
  // mainteinance cost of those is very low. Both the new byte-pipe and the
  // old endpoints run exactly the same code. The {de,}serialization format is
  // the same, the only difference is only who does the method demuxing.
  // The methods of this class are mirrors (modulo {un,}marshalling of args) of
  // the corresponding names in trace_processor.h . See that header for docs.

  base::Status Parse(TraceBlobView);
  base::Status NotifyEndOfFile();
  std::string GetCurrentTraceName();
  std::vector<uint8_t> ComputeMetric(const uint8_t*, size_t);
  std::vector<uint8_t> ComputeTraceSummary(const uint8_t*, size_t);
  void EnableMetatrace(const uint8_t*, size_t);
  std::vector<uint8_t> DisableAndReadMetatrace();
  std::vector<uint8_t> GetStatus();

  // Creates a new RPC session by deleting all tables and views that have been
  // created (by the UI or user) after the trace was loaded; built-in
  // tables/view created by the ingestion process are preserved.
  void RestoreInitialTables();

  // Runs a query and returns results in batch. Each batch is a proto-encoded
  // TraceProcessor.QueryResult message and contains a variable number of rows.
  // The callbacks are called inline, so the whole callstack looks as follows:
  // Query(..., callback)
  //   callback(..., has_more=true)
  //   ...
  //   callback(..., has_more=false)
  //   (Query() returns at this point).
  using QueryResultBatchCallback = std::function<
      void(const uint8_t* /*buf*/, size_t /*len*/, bool /*has_more*/)>;
  void Query(const uint8_t*, size_t, const QueryResultBatchCallback&);

  // Streams an export using the same callback pattern as Query(): called
  // inline, once per chunk, with |has_more| false on the last call. Returning
  // an error aborts the export.
  using ExportCallback = std::function<
      base::Status(const uint8_t* /*buf*/, size_t /*len*/, bool /*has_more*/)>;
  static std::optional<TraceProcessor::ExportFormat> ParseExportFormat(int32_t);
  base::Status Export(TraceProcessor::ExportFormat, const ExportCallback&);

  TraceProcessor* trace_processor() const { return trace_processor_.get(); }

 private:
  friend class RpcExecutor;
  class InlineDispatcher;

  base::Status ExportSqlite(const ExportCallback&);

  // Runs one of a stream's items: a request, a framing error or the end of
  // a request's responses. Always on one thread (thread_checker_).
  void Handle(StreamItem);
  void ParseRpcRequest(Outbox&, protozero::ProtoRingBuffer::Message);
  void DrainStream(Stream&);
  void ResetTraceProcessor(const uint8_t*, size_t);
  base::Status RegisterSqlPackage(protozero::ConstBytes);
  void ResetTraceProcessorInternal(const Config&);
  void MaybePrintProgress();
  Iterator QueryInternal(const uint8_t*, size_t);
  void ComputeMetricInternal(const uint8_t*,
                             size_t,
                             protos::pbzero::ComputeMetricResult*);
  void ComputeTraceSummaryInternal(const uint8_t*,
                                   size_t,
                                   protos::pbzero::TraceSummaryResult*);
  void DisableAndReadMetatraceInternal(
      protos::pbzero::DisableAndReadMetatraceResult*);

  Config default_config_;
  TraceProcessor::PlatformInterface* platform_ = nullptr;
  std::function<void(TraceProcessor*)> on_trace_processor_created_;

  Config current_config_;
  std::unique_ptr<TraceProcessor> trace_processor_;
  // Deliberately shared by every Stream: a second peer talking to the same
  // TraceProcessor breaks the sequence, which is how that is detected.
  int64_t tx_seq_id_ = 0;
  int64_t rx_seq_id_ = 0;
  bool eof_ = false;
  int64_t t_parse_started_ = 0;
  size_t bytes_last_progress_ = 0;
  size_t bytes_parsed_ = 0;

  // Manages Summarizer instances keyed by caller-provided ID.
  base::FlatHashMap<std::string, std::unique_ptr<Summarizer>> summarizers_;

  // For streams without a dispatcher of their own.
  std::unique_ptr<Dispatcher> inline_dispatcher_;

  // The trace processor and the sequence ids are only used on one thread:
  // the one running the requests (Handle()).
  PERFETTO_THREAD_CHECKER(thread_checker_)
};

}  // namespace trace_processor
}  // namespace perfetto

#endif  // SRC_TRACE_PROCESSOR_RPC_RPC_H_
