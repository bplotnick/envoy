#include "source/extensions/http/injected_credentials/dynamic_modules/credential_injector.h"

#include <chrono>
#include <optional>
#include <string>
#include <utility>

#include "envoy/upstream/cluster_manager.h"

#include "source/common/common/assert.h"
#include "source/common/common/fmt.h"
#include "source/common/common/thread.h"

#include "absl/container/inlined_vector.h"
#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Extensions {
namespace Http {
namespace InjectedCredentials {
namespace DynamicModules {

DynamicModuleCredentialInjector::DynamicModuleCredentialInjector(
    absl::string_view injector_name, absl::string_view injector_config,
    Extensions::DynamicModules::DynamicModulePtr dynamic_module,
    absl::string_view stats_scope_prefix, Server::Configuration::ServerFactoryContext& context)
    : injector_name_(injector_name), injector_config_(injector_config), context_(context),
      main_thread_dispatcher_(context.mainThreadDispatcher()),
      stats_scope_(context.scope().createScope(std::string(stats_scope_prefix))),
      metrics_(*stats_scope_), dynamic_module_(std::move(dynamic_module)) {}

DynamicModuleCredentialInjector::~DynamicModuleCredentialInjector() {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  // Stop file watcher and init target first so no new callbacks fire during teardown.
  file_watcher_.reset();
  init_target_.reset();

  // Cancel any pending HTTP callouts safely by extracting each entry before calling cancel().
  while (!http_callouts_.empty()) {
    auto it = http_callouts_.begin();
    auto callout = std::move(it->second);
    http_callouts_.erase(it);
    if (callout->request_ != nullptr) {
      auto* request = callout->request_;
      callout->request_ = nullptr;
      request->cancel();
    }
  }

  if (in_module_config_ != nullptr && on_config_destroy_ != nullptr) {
    on_config_destroy_(in_module_config_);
  }
}

absl::Status DynamicModuleCredentialInjector::inject(::Envoy::Http::RequestHeaderMap& headers,
                                                     bool overwrite) {
  CredentialInjectorContext context{headers, std::nullopt};
  const envoy_dynamic_module_type_credential_injector_result result =
      on_inject_(in_module_config_, static_cast<void*>(&context), overwrite);
  switch (result) {
  case envoy_dynamic_module_type_credential_injector_result_Injected:
    return absl::OkStatus();
  case envoy_dynamic_module_type_credential_injector_result_AlreadyExists:
    if (overwrite) {
      ENVOY_LOG(warn,
                "Dynamic module credential injector '{}' returned AlreadyExists when overwrite is "
                "true; treating as failure",
                injector_name_);
      return absl::InternalError(
          "Dynamic module credential injector returned AlreadyExists when overwrite is true");
    }
    return absl::AlreadyExistsError("Credential already exists in the header");
  case envoy_dynamic_module_type_credential_injector_result_Failed:
    return absl::InternalError(context.error_details.has_value() && !context.error_details->empty()
                                   ? *context.error_details
                                   : "Failed to inject credential");
  }
  ENVOY_LOG(warn,
            "Dynamic module credential injector '{}' returned unknown result {}; treating as "
            "failure",
            injector_name_, static_cast<int>(result));
  return absl::InternalError("Dynamic module credential injector returned unknown result");
}

void DynamicModuleCredentialInjector::armInitTarget(Init::Manager& init_manager) {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  if (on_init_ == nullptr) {
    return;
  }

  if (init_manager.state() == Init::Manager::State::Uninitialized) {
    init_target_ = std::make_unique<Init::TargetImpl>(
        fmt::format("dynamic_modules_credential_injector_{}", injector_name_), [this]() {
          init_initializing_ = true;
          const bool done = on_init_(thisAsVoidPtr(), in_module_config_);
          if (init_initializing_ && (done || init_complete_signaled_)) {
            init_complete_signaled_ = true;
            init_initializing_ = false;
            init_target_->ready();
          }
        });
    init_manager.add(*init_target_);
  } else {
    // The init manager is already initializing or initialized (for example, an upstream filter
    // added dynamically after startup), so run on_init immediately without blocking init.
    init_complete_signaled_ = true;
    on_init_(thisAsVoidPtr(), in_module_config_);
  }
}

void DynamicModuleCredentialInjector::signalInitComplete() {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  if (init_complete_signaled_) {
    return;
  }
  init_complete_signaled_ = true;
  if (init_target_ != nullptr && init_initializing_) {
    init_initializing_ = false;
    init_target_->ready();
    ENVOY_LOG(debug, "Dynamic module credential injector '{}': init target signaled complete",
              injector_name_);
  }
}

void DynamicModuleCredentialInjector::postSignalInitComplete() {
  main_thread_dispatcher_.post([weak_self = weak_from_this()]() {
    if (auto self = weak_self.lock()) {
      self->signalInitComplete();
    }
  });
}

envoy_dynamic_module_type_http_callout_init_result DynamicModuleCredentialInjector::sendHttpCallout(
    uint64_t* callout_id_out, absl::string_view cluster_name,
    ::Envoy::Http::RequestMessagePtr&& message, uint64_t timeout_milliseconds) {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  if (on_http_callout_done_ == nullptr) {
    ENVOY_LOG(debug,
              "Dynamic module credential injector '{}': HTTP callout requested but "
              "envoy_dynamic_module_on_credential_injector_http_callout_done is not "
              "implemented",
              injector_name_);
    return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
  }

  Upstream::ThreadLocalCluster* cluster =
      context_.clusterManager().getThreadLocalCluster(cluster_name);
  if (cluster == nullptr) {
    return envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound;
  }

  ::Envoy::Http::AsyncClient::RequestOptions options;
  if (timeout_milliseconds > 0) {
    options.setTimeout(std::chrono::milliseconds(timeout_milliseconds));
  }

  const uint64_t callout_id = next_callout_id_++;
  auto callback = std::make_unique<HttpCalloutCallback>(*this, callout_id);
  HttpCalloutCallback& callback_ref = *callback;

  ::Envoy::Http::AsyncClient::Request* request =
      cluster->httpAsyncClient().send(std::move(message), callback_ref, options);
  if (request == nullptr) {
    return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
  }

  callback_ref.request_ = request;
  http_callouts_.emplace(callout_id, std::move(callback));
  if (callout_id_out != nullptr) {
    *callout_id_out = callout_id;
  }
  return envoy_dynamic_module_type_http_callout_init_result_Success;
}

void DynamicModuleCredentialInjector::HttpCalloutCallback::onSuccess(
    const ::Envoy::Http::AsyncClient::Request&, ::Envoy::Http::ResponseMessagePtr&& response) {
  if (request_ == nullptr) {
    return;
  }
  request_ = nullptr;

  DynamicModuleCredentialInjector& parent = parent_;
  const uint64_t callout_id = callout_id_;
  auto it = parent.http_callouts_.find(callout_id);
  if (it == parent.http_callouts_.end()) {
    return;
  }
  // Extract the callback entry before invoking the module hook so reentrant callouts are safe.
  auto self_callback = std::move(it->second);
  parent.http_callouts_.erase(it);

  // Hold a strong reference for the duration of the module hook.
  DynamicModuleCredentialInjectorSharedPtr config = parent.shared_from_this();
  if (config->in_module_config_ == nullptr || config->on_http_callout_done_ == nullptr) {
    return;
  }

  absl::InlinedVector<envoy_dynamic_module_type_envoy_http_header, 16> headers_vector;
  headers_vector.reserve(response->headers().size());
  response->headers().iterate([&headers_vector](const ::Envoy::Http::HeaderEntry& header)
                                  -> ::Envoy::Http::HeaderMap::Iterate {
    headers_vector.emplace_back(envoy_dynamic_module_type_envoy_http_header{
        const_cast<char*>(header.key().getStringView().data()), header.key().getStringView().size(),
        const_cast<char*>(header.value().getStringView().data()),
        header.value().getStringView().size()});
    return ::Envoy::Http::HeaderMap::Iterate::Continue;
  });

  Envoy::Buffer::RawSliceVector body = response->body().getRawSlices(std::nullopt);

  absl::InlinedVector<envoy_dynamic_module_type_envoy_http_header, 8> trailers_vector;
  if (response->trailers() != nullptr) {
    trailers_vector.reserve(response->trailers()->size());
    response->trailers()->iterate([&trailers_vector](const ::Envoy::Http::HeaderEntry& trailer)
                                      -> ::Envoy::Http::HeaderMap::Iterate {
      trailers_vector.emplace_back(envoy_dynamic_module_type_envoy_http_header{
          const_cast<char*>(trailer.key().getStringView().data()),
          trailer.key().getStringView().size(),
          const_cast<char*>(trailer.value().getStringView().data()),
          trailer.value().getStringView().size()});
      return ::Envoy::Http::HeaderMap::Iterate::Continue;
    });
  }

  config->on_http_callout_done_(
      config->thisAsVoidPtr(), config->in_module_config_, callout_id,
      envoy_dynamic_module_type_http_callout_result_Success,
      headers_vector.empty() ? nullptr : headers_vector.data(), headers_vector.size(),
      body.empty() ? nullptr
                   : reinterpret_cast<envoy_dynamic_module_type_envoy_buffer*>(body.data()),
      body.size(), trailers_vector.empty() ? nullptr : trailers_vector.data(),
      trailers_vector.size());
}

void DynamicModuleCredentialInjector::HttpCalloutCallback::onFailure(
    const ::Envoy::Http::AsyncClient::Request&, ::Envoy::Http::AsyncClient::FailureReason reason) {
  if (request_ == nullptr) {
    return;
  }
  request_ = nullptr;

  DynamicModuleCredentialInjector& parent = parent_;
  const uint64_t callout_id = callout_id_;
  auto it = parent.http_callouts_.find(callout_id);
  if (it == parent.http_callouts_.end()) {
    return;
  }
  auto self_callback = std::move(it->second);
  parent.http_callouts_.erase(it);

  if (parent.in_module_config_ == nullptr || parent.on_http_callout_done_ == nullptr) {
    return;
  }

  envoy_dynamic_module_type_http_callout_result result;
  switch (reason) {
  case ::Envoy::Http::AsyncClient::FailureReason::Reset:
    result = envoy_dynamic_module_type_http_callout_result_Reset;
    break;
  case ::Envoy::Http::AsyncClient::FailureReason::ExceedResponseBufferLimit:
    result = envoy_dynamic_module_type_http_callout_result_ExceedResponseBufferLimit;
    break;
  }

  // Post to the main thread dispatcher to avoid reentrancy inside cluster manager updates.
  parent.main_thread_dispatcher_.post(
      [weak_config = parent.weak_from_this(), callout_id, result]() {
        if (auto config = weak_config.lock()) {
          if (config->in_module_config_ != nullptr && config->on_http_callout_done_ != nullptr) {
            config->on_http_callout_done_(config->thisAsVoidPtr(), config->in_module_config_,
                                          callout_id, result, nullptr, 0, nullptr, 0, nullptr, 0);
          }
        }
      });
}

bool DynamicModuleCredentialInjector::addFileWatch(absl::string_view path, uint32_t events) {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  if (path.empty() || on_file_changed_ == nullptr) {
    return false;
  }

  Filesystem::WatcherPtr new_watcher;
  Filesystem::Watcher* watcher = file_watcher_.get();
  if (watcher == nullptr) {
    new_watcher = main_thread_dispatcher_.createFilesystemWatcher();
    watcher = new_watcher.get();
  }

  const std::string path_str(path);
  absl::Status status = watcher->addWatch(
      path_str, events,
      [weak_config = weak_from_this(), path_str](uint32_t fired_events) -> absl::Status {
        if (auto config = weak_config.lock()) {
          if (config->in_module_config_ != nullptr && config->on_file_changed_ != nullptr) {
            config->on_file_changed_(config->thisAsVoidPtr(), config->in_module_config_,
                                     {path_str.data(), path_str.size()}, fired_events);
          }
        }
        return absl::OkStatus();
      });
  if (status.ok() && new_watcher != nullptr) {
    file_watcher_ = std::move(new_watcher);
  }
  return status.ok();
}

absl::StatusOr<DynamicModuleCredentialInjectorSharedPtr> newDynamicModuleCredentialInjector(
    absl::string_view injector_name, absl::string_view injector_config,
    Extensions::DynamicModules::DynamicModulePtr dynamic_module, absl::string_view stats_prefix,
    absl::string_view metrics_namespace, Server::Configuration::ServerFactoryContext& context,
    Init::Manager& init_manager) {
  ASSERT_IS_MAIN_OR_TEST_THREAD();

  // Required ABI symbols: missing any of these is a module-level load error (NotFound).
  auto on_config_new = dynamic_module->getFunctionPointer<OnCredentialInjectorConfigNewType>(
      "envoy_dynamic_module_on_credential_injector_config_new");
  if (!on_config_new.ok()) {
    return absl::NotFoundError(on_config_new.status().message());
  }

  auto on_config_destroy =
      dynamic_module->getFunctionPointer<OnCredentialInjectorConfigDestroyType>(
          "envoy_dynamic_module_on_credential_injector_config_destroy");
  if (!on_config_destroy.ok()) {
    return absl::NotFoundError(on_config_destroy.status().message());
  }

  auto on_inject = dynamic_module->getFunctionPointer<OnCredentialInjectorInjectType>(
      "envoy_dynamic_module_on_credential_injector_inject");
  if (!on_inject.ok()) {
    return absl::NotFoundError(on_inject.status().message());
  }

  // Optional ABI symbols: absent symbols simply mean the module does not use that capability.
  auto on_init = dynamic_module->getFunctionPointer<OnCredentialInjectorInitType>(
      "envoy_dynamic_module_on_credential_injector_init");
  auto on_http_callout_done =
      dynamic_module->getFunctionPointer<OnCredentialInjectorHttpCalloutDoneType>(
          "envoy_dynamic_module_on_credential_injector_http_callout_done");
  auto on_timer_fired = dynamic_module->getFunctionPointer<OnCredentialInjectorTimerFiredType>(
      "envoy_dynamic_module_on_credential_injector_timer_fired");
  auto on_file_changed = dynamic_module->getFunctionPointer<OnCredentialInjectorFileChangedType>(
      "envoy_dynamic_module_on_credential_injector_file_changed");

  const std::string stats_scope_prefix = metrics_namespace.empty()
                                             ? std::string(stats_prefix)
                                             : absl::StrCat(stats_prefix, metrics_namespace, ".");

  // Route deletion onto the main thread if a worker thread drops the last reference during
  // listener/route drain, so main-thread resources and on_config_destroy always run on main.
  Event::Dispatcher& main_dispatcher = context.mainThreadDispatcher();
  DynamicModuleCredentialInjectorSharedPtr injector(
      new DynamicModuleCredentialInjector(injector_name, injector_config, std::move(dynamic_module),
                                          stats_scope_prefix, context),
      [&main_dispatcher](DynamicModuleCredentialInjector* ptr) {
        if (Thread::MainThread::isMainOrTestThread()) {
          delete ptr;
        } else {
          main_dispatcher.deleteInDispatcherThread(
              std::unique_ptr<const Event::DispatcherThreadDeletable>(ptr));
        }
      });

  injector->on_config_destroy_ = on_config_destroy.value();
  injector->on_inject_ = on_inject.value();
  if (on_init.ok()) {
    injector->on_init_ = on_init.value();
  }
  if (on_http_callout_done.ok()) {
    injector->on_http_callout_done_ = on_http_callout_done.value();
  }
  if (on_timer_fired.ok()) {
    injector->on_timer_fired_ = on_timer_fired.value();
  }
  if (on_file_changed.ok()) {
    injector->on_file_changed_ = on_file_changed.value();
  }

  envoy_dynamic_module_type_envoy_buffer name_buf = {.ptr = injector->injector_name_.data(),
                                                     .length = injector->injector_name_.size()};
  envoy_dynamic_module_type_envoy_buffer config_buf = {.ptr = injector->injector_config_.data(),
                                                       .length = injector->injector_config_.size()};
  injector->in_module_config_ =
      (*on_config_new.value())(injector->thisAsVoidPtr(), name_buf, config_buf);
  injector->stat_creation_frozen_.store(true, std::memory_order_release);

  if (injector->in_module_config_ == nullptr) {
    return absl::InvalidArgumentError(
        "Failed to initialize dynamic module credential injector config");
  }

  injector->armInitTarget(init_manager);
  return injector;
}

} // namespace DynamicModules
} // namespace InjectedCredentials
} // namespace Http
} // namespace Extensions
} // namespace Envoy
