// SPDX-License-Identifier: LGPL-3.0-or-later
#define NAPI_VERSION 8
#include <napi.h>

#include "pxsteamdl/pxsteamdl.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace {

// ErrorKind as it appears in JavaScript.
const char* KindName(pxsteamdl::ErrorKind kind) {
  switch (kind) {
    case pxsteamdl::ErrorKind::kNone:
      return "none";
    case pxsteamdl::ErrorKind::kCancelled:
      return "cancelled";
    case pxsteamdl::ErrorKind::kNotFound:
      return "notFound";
    case pxsteamdl::ErrorKind::kRejected:
      return "rejected";
    case pxsteamdl::ErrorKind::kNetwork:
      return "network";
    case pxsteamdl::ErrorKind::kData:
      return "data";
    case pxsteamdl::ErrorKind::kFilesystem:
      return "filesystem";
    case pxsteamdl::ErrorKind::kOther:
      break;
  }
  return "other";
}

// Item IDs and byte counts stay below 2^53 in practice, so they are plain JavaScript numbers.
Napi::Number Num(Napi::Env env, std::uint64_t value) { return Napi::Number::New(env, static_cast<double>(value)); }

Napi::Object ToJs(Napi::Env env, const pxsteamdl::Progress& p) {
  Napi::Object o = Napi::Object::New(env);
  o.Set("itemId", Num(env, p.item_id));
  o.Set("appId", Num(env, p.app_id));
  o.Set("title", p.title);
  o.Set("downloadedBytes", Num(env, p.downloaded_bytes));
  o.Set("downloadedTotal", Num(env, p.downloaded_total));
  o.Set("unpackedBytes", Num(env, p.unpacked_bytes));
  o.Set("unpackedTotal", Num(env, p.unpacked_total));
  return o;
}

Napi::Object ToJs(Napi::Env env, const pxsteamdl::ItemInfo& i) {
  Napi::Object o = Napi::Object::New(env);
  o.Set("itemId", Num(env, i.item_id));
  o.Set("appId", Num(env, i.app_id));
  o.Set("title", i.title);
  o.Set("error", i.error);
  o.Set("errorKind", KindName(i.error_kind));
  o.Set("ok", i.ok());
  o.Set("cancelled", i.cancelled());
  return o;
}

Napi::Object ToJs(Napi::Env env, const pxsteamdl::Result& r) {
  const std::u8string path = r.path.u8string();
  Napi::Object o = Napi::Object::New(env);
  o.Set("itemId", Num(env, r.item_id));
  o.Set("appId", Num(env, r.app_id));
  o.Set("title", r.title);
  o.Set("path", std::string(path.begin(), path.end()));
  o.Set("error", r.error);
  o.Set("errorKind", KindName(r.error_kind));
  o.Set("downloadedBytes", Num(env, r.downloaded_bytes));
  o.Set("unpackedBytes", Num(env, r.unpacked_bytes));
  o.Set("ok", r.ok());
  o.Set("cancelled", r.cancelled());
  return o;
}

Napi::Error MakeError(Napi::Env env, const std::string& message, pxsteamdl::ErrorKind kind) {
  Napi::Error error = Napi::Error::New(env, message);
  error.Value().Set("kind", KindName(kind));
  return error;
}

// A failure of the whole operation, carried to the JavaScript side.
struct Failure {
  std::string message;
  pxsteamdl::ErrorKind kind = pxsteamdl::ErrorKind::kOther;
};

Failure ToFailure(const std::exception_ptr& pointer) {
  try {
    std::rethrow_exception(pointer);
  } catch (const pxsteamdl::Error& e) {
    return {e.what(), e.kind()};
  } catch (const std::exception& e) {
    return {e.what(), pxsteamdl::ErrorKind::kOther};
  } catch (...) {
    return {"unknown error", pxsteamdl::ErrorKind::kOther};
  }
}

// A message from a worker thread to the JavaScript thread.
using ClientPtr = std::shared_ptr<pxsteamdl::Client>;

// The newest progress of one item. At most one tick per item is queued for the JavaScript thread at a time, so a
// busy event loop sees the latest numbers when it gets to them, and the queue cannot grow with the download.
struct ProgressSlot {
  std::mutex mutex;
  std::optional<pxsteamdl::Progress> latest;
  bool queued = false;
};
struct ProgressTick {
  std::shared_ptr<ProgressSlot> slot;
};

using Message = std::variant<pxsteamdl::Progress, ProgressTick, pxsteamdl::ItemInfo, std::vector<pxsteamdl::Result>,
                             ClientPtr, Failure>;

Napi::Object WrapClient(Napi::Env env, ClientPtr client);

// Everything below is touched on the JavaScript thread only.
struct Context {
  explicit Context(Napi::Env env) : deferred(Napi::Promise::Deferred::New(env)) {}
  Napi::Promise::Deferred deferred;
  Napi::FunctionReference on_progress;
  Napi::FunctionReference on_resolved;
};

void Deliver(Napi::Env env, Napi::Function /*unused*/, Context* context, Message* raw) {
  const std::unique_ptr<Message> message(raw);
  if (env == nullptr) return;  // shutting down
  if (const auto* progress = std::get_if<pxsteamdl::Progress>(message.get())) {
    if (!context->on_progress.IsEmpty()) context->on_progress.Call({ToJs(env, *progress)});
  } else if (const auto* tick = std::get_if<ProgressTick>(message.get())) {
    std::optional<pxsteamdl::Progress> latest;
    {
      const std::lock_guard lock(tick->slot->mutex);
      latest = std::move(tick->slot->latest);
      tick->slot->latest.reset();
      tick->slot->queued = false;
    }
    if (latest && !context->on_progress.IsEmpty()) context->on_progress.Call({ToJs(env, *latest)});
  } else if (const auto* info = std::get_if<pxsteamdl::ItemInfo>(message.get())) {
    if (!context->on_resolved.IsEmpty()) context->on_resolved.Call({ToJs(env, *info)});
  } else if (const auto* results = std::get_if<std::vector<pxsteamdl::Result>>(message.get())) {
    Napi::Array array = Napi::Array::New(env, results->size());
    for (std::size_t i = 0; i < results->size(); ++i)
      array.Set(static_cast<std::uint32_t>(i), ToJs(env, (*results)[i]));
    context->deferred.Resolve(array);
  } else if (auto* client = std::get_if<ClientPtr>(message.get())) {
    context->deferred.Resolve(WrapClient(env, std::move(*client)));
  } else {
    const auto& failure = std::get<Failure>(*message);
    context->deferred.Reject(MakeError(env, failure.message, failure.kind).Value());
  }
}

using Channel = Napi::TypedThreadSafeFunction<Context, Message, Deliver>;

// Queues a message for the JavaScript thread; frees it if the environment is already shutting down.
void Post(const Channel& channel, std::unique_ptr<Message> message) {
  if (channel.NonBlockingCall(message.get()) == napi_ok) message.release();
}

Channel MakeChannel(Napi::Env env, std::unique_ptr<Context> context, const char* name) {
  // The queue is unbounded and the channel is released after the last message, so no message is lost; the
  // pending promise keeps the event loop alive, like any other asynchronous operation.
  return Channel::New(env, name, 0, 1, context.release(), [](Napi::Env, void*, Context* c) { delete c; });
}

class CancelToken : public Napi::ObjectWrap<CancelToken> {
 public:
  static void Init(Napi::Env env, Napi::Object exports) {
    exports.Set("CancelToken", DefineClass(env, "CancelToken", {InstanceMethod("cancel", &CancelToken::Cancel)}));
  }
  explicit CancelToken(const Napi::CallbackInfo& info) : ObjectWrap(info) {}
  std::stop_source source;

 private:
  Napi::Value Cancel(const Napi::CallbackInfo& info) {
    source.request_stop();
    return info.Env().Undefined();
  }
};

// Work running on threads of this addon. When the environment shuts down (process exit, a worker_thread ending),
// they are told to stop and awaited, so that none of them is still inside libcurl or mbedTLS while the process
// tears down its static objects.
class Shared {
 public:
  void Enter() {
    const std::lock_guard lock(m_mutex);
    ++m_active;
  }
  void Leave() {
    const std::lock_guard lock(m_mutex);
    --m_active;
    m_idle.notify_all();
  }
  std::stop_token Token() const { return m_shutdown.get_token(); }
  void Shutdown() {
    m_shutdown.request_stop();
    std::unique_lock lock(m_mutex);
    m_idle.wait(lock, [this] { return m_active == 0; });
  }

 private:
  std::mutex m_mutex;
  std::condition_variable m_idle;
  unsigned m_active = 0;
  std::stop_source m_shutdown;
};

struct AddonData {
  Napi::FunctionReference client;
  std::shared_ptr<Shared> shared = std::make_shared<Shared>();
};

class Client : public Napi::ObjectWrap<Client> {
 public:
  static void Init(Napi::Env env, Napi::Object exports) {
    Napi::Function function = DefineClass(env, "Client", {InstanceMethod("download", &Client::Download)});
    // Per-environment, so that the reference is released while its environment still exists. A static one would
    // be destroyed at process exit, after the environment is gone.
    auto* data = new AddonData{Napi::Persistent(function), std::make_shared<Shared>()};
    env.SetInstanceData(data);
    env.AddCleanupHook([shared = data->shared] { shared->Shutdown(); });
    exports.Set("Client", function);
    exports.Set("createClient", Napi::Function::New(env, Create));
  }

  explicit Client(const Napi::CallbackInfo& info) : ObjectWrap(info) {}

  void Set(ClientPtr client) { m_client = std::move(client); }

  // createClient({ proxy, connectTimeout, stallTimeout }): Promise<Client>; the logon runs on its own thread.
  static Napi::Value Create(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::Object settings = info[0].As<Napi::Object>();
    pxsteamdl::ClientOptions options;
    if (settings.Get("proxy").IsString()) options.proxy = settings.Get("proxy").As<Napi::String>().Utf8Value();
    options.connect_timeout = std::chrono::seconds(settings.Get("connectTimeout").As<Napi::Number>().Int64Value());
    options.stall_timeout = std::chrono::seconds(settings.Get("stallTimeout").As<Napi::Number>().Int64Value());

    auto context = std::make_unique<Context>(env);
    Napi::Promise promise = context->deferred.Promise();
    Channel channel = MakeChannel(env, std::move(context), "pxsteamdl.createClient");
    auto shared = env.GetInstanceData<AddonData>()->shared;
    shared->Enter();
    std::thread([channel, shared, options = std::move(options)]() mutable {
      std::unique_ptr<Message> message;
      try {
        message = std::make_unique<Message>(std::make_shared<pxsteamdl::Client>(options));
      } catch (...) {
        message = std::make_unique<Message>(ToFailure(std::current_exception()));
      }
      Post(channel, std::move(message));
      channel.Release();
      shared->Leave();
    }).detach();
    return promise;
  }

 private:
  // download(ids: bigint[], root, parallelItems, threadsPerItem, onProgress, onResolved, cancelToken, byApp):
  // Promise<Result[]>
  Napi::Value Download(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    std::vector<std::uint64_t> ids;
    Napi::Array id_array = info[0].As<Napi::Array>();
    for (std::uint32_t i = 0; i < id_array.Length(); ++i) {
      bool lossless = false;
      ids.push_back(id_array.Get(i).As<Napi::BigInt>().Uint64Value(&lossless));
    }
    const std::string root_utf8 = info[1].As<Napi::String>().Utf8Value();
    const std::filesystem::path root(std::u8string(root_utf8.begin(), root_utf8.end()));

    pxsteamdl::Options options;
    options.by_app = info[7].As<Napi::Boolean>().Value();
    options.parallel_items = info[2].As<Napi::Number>().Uint32Value();
    options.threads_per_item = info[3].As<Napi::Number>().Uint32Value();
    // Stopped by the caller's token or by the shutdown of the environment, whichever comes first.
    auto shared = env.GetInstanceData<AddonData>()->shared;
    auto stop = std::make_shared<std::stop_source>();
    options.stop = stop->get_token();
    std::optional<std::stop_token> caller;
    if (auto* token = info[6].IsObject() ? CancelToken::Unwrap(info[6].As<Napi::Object>()) : nullptr) {
      caller = token->source.get_token();
    }

    auto context = std::make_unique<Context>(env);
    if (info[4].IsFunction()) context->on_progress = Napi::Persistent(info[4].As<Napi::Function>());
    if (info[5].IsFunction()) context->on_resolved = Napi::Persistent(info[5].As<Napi::Function>());
    const bool want_progress = !context->on_progress.IsEmpty();
    const bool want_resolved = !context->on_resolved.IsEmpty();
    Napi::Promise promise = context->deferred.Promise();
    Channel channel = MakeChannel(env, std::move(context), "pxsteamdl.download");

    if (want_progress) {
      std::unordered_map<std::uint64_t, std::shared_ptr<ProgressSlot>> slots;
      for (const std::uint64_t id : ids) slots.emplace(id, std::make_shared<ProgressSlot>());
      options.on_progress = [channel, slots = std::move(slots)](const pxsteamdl::Progress& progress) {
        const auto found = slots.find(progress.item_id);
        if (found == slots.end()) {
          Post(channel, std::make_unique<Message>(progress));
          return;
        }
        const auto& slot = found->second;
        {
          const std::lock_guard lock(slot->mutex);
          slot->latest = progress;
          if (std::exchange(slot->queued, true)) return;
        }
        Post(channel, std::make_unique<Message>(ProgressTick{slot}));
      };
    }
    if (want_resolved) {
      options.on_resolved = [channel](const pxsteamdl::ItemInfo& item) {
        Post(channel, std::make_unique<Message>(item));
      };
    }

    shared->Enter();
    std::thread([channel, shared, stop, caller, client = m_client, ids = std::move(ids), root,
                 options = std::move(options)]() mutable {
      const auto request_stop = [&stop] { stop->request_stop(); };
      const std::stop_callback on_shutdown(shared->Token(), request_stop);
      std::optional<std::stop_callback<decltype(request_stop)>> on_cancel;
      if (caller) on_cancel.emplace(*caller, request_stop);
      std::unique_ptr<Message> message;
      try {
        message = std::make_unique<Message>(client->download(ids, root, options));
      } catch (...) {
        message = std::make_unique<Message>(ToFailure(std::current_exception()));
      }
      // Same queue as the callbacks above, so the promise settles after the last of them was called.
      Post(channel, std::move(message));
      channel.Release();
      client.reset();  // the last reference may be this one: release it before the shutdown can stop waiting
      shared->Leave();
    }).detach();
    return promise;
  }

  ClientPtr m_client;
};

Napi::Object WrapClient(Napi::Env env, ClientPtr client) {
  Napi::Object object = env.GetInstanceData<AddonData>()->client.New({});
  Client::Unwrap(object)->Set(std::move(client));
  return object;
}

Napi::Object Init(Napi::Env env, Napi::Object exports) {
  CancelToken::Init(env, exports);
  Client::Init(env, exports);
  exports.Set("version", std::string(pxsteamdl::Version()));
  return exports;
}

}  // namespace

NODE_API_MODULE(pxsteamdl, Init)
