#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "envoy/common/optref.h"
#include "envoy/event/dispatcher.h"
#include "envoy/event/timer.h"
#include "envoy/filesystem/watcher.h"
#include "envoy/http/async_client.h"
#include "envoy/http/header_map.h"
#include "envoy/init/manager.h"
#include "envoy/server/factory_context.h"
#include "envoy/stats/scope.h"

#include "source/common/common/logger.h"
#include "source/common/common/statusor.h"
#include "source/common/init/target_impl.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"
#include "source/extensions/dynamic_modules/metric_registry.h"
#include "source/extensions/http/injected_credentials/common/credential.h"

#include "absl/container/flat_hash_map.h"

namespace Envoy {
namespace Extensions {
namespace Http {
namespace InjectedCredentials {
namespace DynamicModules {

// Type aliases for function pointers resolved from the module.
using OnCredentialInjectorConfigNewType =
    decltype(&envoy_dynamic_module_on_credential_injector_config_new);
using OnCredentialInjectorConfigDestroyType =
    decltype(&envoy_dynamic_module_on_credential_injector_config_destroy);
using OnCredentialInjectorInjectType =
    decltype(&envoy_dynamic_module_on_credential_injector_inject);
using OnCredentialInjectorInitType = decltype(&envoy_dynamic_module_on_credential_injector_init);
using OnCredentialInjectorHttpCalloutDoneType =
    decltype(&envoy_dynamic_module_on_credential_injector_http_callout_done);
using OnCredentialInjectorTimerFiredType =
    decltype(&envoy_dynamic_module_on_credential_injector_timer_fired);
using OnCredentialInjectorFileChangedType =
    decltype(&envoy_dynamic_module_on_credential_injector_file_changed);

/**
 * Per-request context passed to the module as the
 * envoy_dynamic_module_type_credential_injector_context_envoy_ptr. It holds the mutable request
 * headers and an optional error message recorded via set_error_details.
 *
 * Stack-allocated for the duration of a single inject() call on the worker thread owning the
 * request, so it holds references to objects that outlive the call and is never shared between
 * threads.
 */
struct CredentialInjectorContext {
  ::Envoy::Http::RequestHeaderMap& headers;
  std::optional<std::string> error_details;
};

class DynamicModuleCredentialInjector;

/**
 * Wrapper for a main-thread timer owned by a dynamic module credential injector.
 * Created via timer_new and destroyed via timer_delete on the main thread.
 */
class DynamicModuleCredentialInjectorTimer : public Event::DispatcherThreadDeletable {
public:
  explicit DynamicModuleCredentialInjectorTimer(Event::Dispatcher& main_thread_dispatcher)
      : main_thread_dispatcher_(main_thread_dispatcher) {}

  void setTimer(Event::TimerPtr timer) { timer_ = std::move(timer); }
  OptRef<Event::Timer> timer() { return makeOptRefFromPtr(timer_.get()); }
  Event::Dispatcher& mainThreadDispatcher() { return main_thread_dispatcher_; }

private:
  Event::Dispatcher& main_thread_dispatcher_;
  Event::TimerPtr timer_;
};

/**
 * CredentialInjector implementation that delegates credential injection to a dynamic module.
 *
 * Exactly one instance is created per configured filter entry on the main thread, and it is owned
 * via shared_ptr by the filter configuration shared by every worker thread. Deletion is routed to
 * the main thread dispatcher so all main-thread resources (timers, file watchers, pending HTTP
 * callouts, init target, and the in-module destroy hook) are always torn down on the main thread.
 *
 * Note: symbol resolution and in-module config creation are done in the factory function
 * newDynamicModuleCredentialInjector() to provide graceful error handling.
 */
class DynamicModuleCredentialInjector
    : public Common::CredentialInjector,
      public Event::DispatcherThreadDeletable,
      public std::enable_shared_from_this<DynamicModuleCredentialInjector>,
      public Logger::Loggable<Logger::Id::dynamic_modules> {
public:
  DynamicModuleCredentialInjector(absl::string_view injector_name,
                                  absl::string_view injector_config,
                                  Extensions::DynamicModules::DynamicModulePtr dynamic_module,
                                  absl::string_view stats_scope_prefix,
                                  Server::Configuration::ServerFactoryContext& context);

  ~DynamicModuleCredentialInjector() override;

  // Common::CredentialInjector
  absl::Status inject(::Envoy::Http::RequestHeaderMap& headers, bool overwrite) override;

  void* thisAsVoidPtr() { return static_cast<void*>(this); }

  /**
   * Sends an asynchronous HTTP callout through an Envoy cluster on the main thread.
   */
  envoy_dynamic_module_type_http_callout_init_result
  sendHttpCallout(uint64_t* callout_id_out, absl::string_view cluster_name,
                  ::Envoy::Http::RequestMessagePtr&& message, uint64_t timeout_milliseconds);

  /**
   * Signals that asynchronous initialization has completed. Idempotent; safe to call on refreshes.
   */
  void signalInitComplete();

  /**
   * Posts signalInitComplete() to the main thread dispatcher (used when called off-thread).
   */
  void postSignalInitComplete();

  /**
   * Registers a filesystem watch on the main thread.
   */
  bool addFileWatch(absl::string_view path, uint32_t events);

  Extensions::DynamicModules::MetricRegistry& metrics() { return metrics_; }
  Event::Dispatcher& mainThreadDispatcher() { return main_thread_dispatcher_; }

  // The corresponding in-module credential injector configuration.
  envoy_dynamic_module_type_credential_injector_config_module_ptr in_module_config_{nullptr};

  // Required function pointers resolved from the module.
  OnCredentialInjectorConfigDestroyType on_config_destroy_{nullptr};
  OnCredentialInjectorInjectType on_inject_{nullptr};

  // Optional function pointers resolved from the module (nullptr if not exported).
  OnCredentialInjectorInitType on_init_{nullptr};
  OnCredentialInjectorHttpCalloutDoneType on_http_callout_done_{nullptr};
  OnCredentialInjectorTimerFiredType on_timer_fired_{nullptr};
  OnCredentialInjectorFileChangedType on_file_changed_{nullptr};

  // Counter creation is allowed only during on_credential_injector_config_new on the main thread.
  std::atomic<bool> stat_creation_frozen_{false};

private:
  // Prevent copy/move: the in-module configuration is destroyed exactly once by the destructor.
  DynamicModuleCredentialInjector(const DynamicModuleCredentialInjector&) = delete;
  DynamicModuleCredentialInjector& operator=(const DynamicModuleCredentialInjector&) = delete;

  void armInitTarget(Init::Manager& init_manager);

  class HttpCalloutCallback : public ::Envoy::Http::AsyncClient::Callbacks {
  public:
    HttpCalloutCallback(DynamicModuleCredentialInjector& parent, uint64_t callout_id)
        : parent_(parent), callout_id_(callout_id) {}

    void onSuccess(const ::Envoy::Http::AsyncClient::Request&,
                   ::Envoy::Http::ResponseMessagePtr&& response) override;
    void onFailure(const ::Envoy::Http::AsyncClient::Request&,
                   ::Envoy::Http::AsyncClient::FailureReason reason) override;
    void onBeforeFinalizeUpstreamSpan(Tracing::Span&,
                                      const ::Envoy::Http::ResponseHeaderMap*) override {}

    DynamicModuleCredentialInjector& parent_;
    const uint64_t callout_id_;
    ::Envoy::Http::AsyncClient::Request* request_{nullptr};
  };

  friend absl::StatusOr<std::shared_ptr<DynamicModuleCredentialInjector>>
  newDynamicModuleCredentialInjector(absl::string_view injector_name,
                                     absl::string_view injector_config,
                                     Extensions::DynamicModules::DynamicModulePtr dynamic_module,
                                     absl::string_view stats_prefix,
                                     absl::string_view metrics_namespace,
                                     Server::Configuration::ServerFactoryContext& context,
                                     Init::Manager& init_manager);

  const std::string injector_name_;
  const std::string injector_config_;
  Server::Configuration::ServerFactoryContext& context_;
  Event::Dispatcher& main_thread_dispatcher_;

  // Owns the scope that metrics_ references. Must precede metrics_.
  const Stats::ScopeSharedPtr stats_scope_;
  Extensions::DynamicModules::MetricRegistry metrics_;

  // Main-thread async state.
  std::unique_ptr<Init::TargetImpl> init_target_;
  bool init_initializing_{false};
  bool init_complete_signaled_{false};
  uint64_t next_callout_id_{1};
  absl::flat_hash_map<uint64_t, std::unique_ptr<HttpCalloutCallback>> http_callouts_;
  // Lazily created on the first successful addFileWatch() call and reused across all watched paths
  // so multiple watches share a single underlying OS watcher (e.g. one inotify fd).
  Filesystem::WatcherPtr file_watcher_;

  // Declared last so it is released only after the destructor body has run the in-module destroy
  // hook: the body runs before members are destroyed, and members are destroyed in reverse
  // declaration order, so the module is still loaded when the hook is called.
  Extensions::DynamicModules::DynamicModulePtr dynamic_module_;
};

using DynamicModuleCredentialInjectorSharedPtr = std::shared_ptr<DynamicModuleCredentialInjector>;

/**
 * Creates a new DynamicModuleCredentialInjector for the given configuration. Must be called on the
 * main thread.
 * @param injector_name the name selecting an implementation inside the module.
 * @param injector_config the configuration bytes for the credential injector.
 * @param dynamic_module the dynamic module to use.
 * @param stats_prefix the filter's stats prefix (e.g. "http.<stat_prefix>.credential_injector.").
 * @param metrics_namespace optional extra namespace segment from DynamicModuleConfig.
 * @param context the server factory context.
 * @param init_manager the init manager used for optional async initialization.
 * @return the new credential injector, a NotFoundError when a required ABI symbol is missing, or
 * an InvalidArgumentError when the in-module configuration failed to initialize.
 */
absl::StatusOr<DynamicModuleCredentialInjectorSharedPtr> newDynamicModuleCredentialInjector(
    absl::string_view injector_name, absl::string_view injector_config,
    Extensions::DynamicModules::DynamicModulePtr dynamic_module, absl::string_view stats_prefix,
    absl::string_view metrics_namespace, Server::Configuration::ServerFactoryContext& context,
    Init::Manager& init_manager);

} // namespace DynamicModules
} // namespace InjectedCredentials
} // namespace Http
} // namespace Extensions
} // namespace Envoy
