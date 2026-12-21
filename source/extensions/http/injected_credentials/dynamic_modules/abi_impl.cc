#include <chrono>
#include <memory>
#include <string>
#include <utility>

#include "envoy/http/header_map.h"

#include "source/common/common/assert.h"
#include "source/common/common/thread.h"
#include "source/common/http/header_utility.h"
#include "source/common/http/message_impl.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/stats/utility.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/abi_context_accessors.h"
#include "source/extensions/dynamic_modules/metric_registry.h"
#include "source/extensions/http/injected_credentials/dynamic_modules/credential_injector.h"

#include "absl/strings/str_cat.h"

// NOLINT(namespace-envoy)

namespace {

using Envoy::makeOptRef;
using Envoy::Extensions::DynamicModules::ContextAccessor;
using Envoy::Extensions::DynamicModules::HeadersMapOptConstRef;
using Envoy::Extensions::DynamicModules::MetricRegistry;
using Envoy::Extensions::Http::InjectedCredentials::DynamicModules::CredentialInjectorContext;
using Envoy::Extensions::Http::InjectedCredentials::DynamicModules::DynamicModuleCredentialInjector;
using Envoy::Extensions::Http::InjectedCredentials::DynamicModules::
    DynamicModuleCredentialInjectorTimer;

CredentialInjectorContext*
injectorContext(envoy_dynamic_module_type_credential_injector_context_envoy_ptr envoy_ptr) {
  return static_cast<CredentialInjectorContext*>(envoy_ptr);
}

DynamicModuleCredentialInjector*
injectorConfig(envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr) {
  return static_cast<DynamicModuleCredentialInjector*>(config_envoy_ptr);
}

HeadersMapOptConstRef requestHeaders(const CredentialInjectorContext* context) {
  return makeOptRef<const ::Envoy::Http::HeaderMap>(context->headers);
}

// Returns false when a module passes a null pointer with a non-zero length, which is invalid.
bool isValidBuffer(envoy_dynamic_module_type_module_buffer buffer) {
  return buffer.ptr != nullptr || buffer.length == 0;
}

// Converts a validated module buffer to an absl::string_view.
absl::string_view toStringView(envoy_dynamic_module_type_module_buffer buffer) {
  if (buffer.ptr == nullptr || buffer.length == 0) {
    return {};
  }
  return absl::string_view(buffer.ptr, buffer.length);
}

// Builds the tag vector using a caller-owned stack-local pool so the registry's shared stat name
// pool is not mutated from worker threads.
Envoy::Stats::StatNameTagVector buildTagsForCredentialInjectorMetric(
    Envoy::Stats::StatNameDynamicPool& dynamic_pool, const Envoy::Stats::StatNameVec& label_names,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length) {
  ASSERT(label_values_length == label_names.size());
  Envoy::Stats::StatNameTagVector tags;
  tags.reserve(label_values_length);
  for (size_t i = 0; i < label_values_length; ++i) {
    auto label_value = dynamic_pool.add(toStringView(label_values[i]));
    tags.push_back(Envoy::Stats::StatNameTag(label_names[i], label_value));
  }
  return tags;
}

} // namespace

extern "C" {

// -----------------------------------------------------------------------------
// Credential Injector Callbacks - Headers
// -----------------------------------------------------------------------------

size_t envoy_dynamic_module_callback_credential_injector_get_headers_size(
    envoy_dynamic_module_type_credential_injector_context_envoy_ptr envoy_ptr) {
  return injectorContext(envoy_ptr)->headers.size();
}

bool envoy_dynamic_module_callback_credential_injector_get_headers(
    envoy_dynamic_module_type_credential_injector_context_envoy_ptr envoy_ptr,
    envoy_dynamic_module_type_envoy_http_header* result_headers) {
  return ContextAccessor::getHeaders(requestHeaders(injectorContext(envoy_ptr)), result_headers);
}

bool envoy_dynamic_module_callback_credential_injector_get_header_value(
    envoy_dynamic_module_type_credential_injector_context_envoy_ptr envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_envoy_buffer* result,
    size_t index, size_t* total_count_out) {
  return ContextAccessor::getHeaderValue(requestHeaders(injectorContext(envoy_ptr)), key, result,
                                         index, total_count_out);
}

bool envoy_dynamic_module_callback_credential_injector_set_header(
    envoy_dynamic_module_type_credential_injector_context_envoy_ptr envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer value) {
  if (!isValidBuffer(key) || !isValidBuffer(value)) {
    return false;
  }
  const absl::string_view key_view = toStringView(key);
  const absl::string_view value_view = toStringView(value);
  if (key_view.empty() || !::Envoy::Http::HeaderUtility::headerNameIsValid(key_view) ||
      !::Envoy::Http::HeaderUtility::headerValueIsValid(value_view)) {
    return false;
  }
  injectorContext(envoy_ptr)->headers.setCopy(::Envoy::Http::LowerCaseString(key_view), value_view);
  return true;
}

bool envoy_dynamic_module_callback_credential_injector_add_header(
    envoy_dynamic_module_type_credential_injector_context_envoy_ptr envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer value) {
  if (!isValidBuffer(key) || !isValidBuffer(value)) {
    return false;
  }
  const absl::string_view key_view = toStringView(key);
  const absl::string_view value_view = toStringView(value);
  if (key_view.empty() || !::Envoy::Http::HeaderUtility::headerNameIsValid(key_view) ||
      !::Envoy::Http::HeaderUtility::headerValueIsValid(value_view)) {
    return false;
  }
  injectorContext(envoy_ptr)->headers.addCopy(::Envoy::Http::LowerCaseString(key_view), value_view);
  return true;
}

bool envoy_dynamic_module_callback_credential_injector_remove_header(
    envoy_dynamic_module_type_credential_injector_context_envoy_ptr envoy_ptr,
    envoy_dynamic_module_type_module_buffer key) {
  if (!isValidBuffer(key)) {
    return false;
  }
  const absl::string_view key_view = toStringView(key);
  if (key_view.empty() || !::Envoy::Http::HeaderUtility::headerNameIsValid(key_view)) {
    return false;
  }
  injectorContext(envoy_ptr)->headers.remove(::Envoy::Http::LowerCaseString(key_view));
  return true;
}

// -----------------------------------------------------------------------------
// Credential Injector Callbacks - Error Details
// -----------------------------------------------------------------------------

void envoy_dynamic_module_callback_credential_injector_set_error_details(
    envoy_dynamic_module_type_credential_injector_context_envoy_ptr envoy_ptr,
    envoy_dynamic_module_type_module_buffer message) {
  if (!isValidBuffer(message)) {
    return;
  }
  injectorContext(envoy_ptr)->error_details = std::string(toStringView(message));
}

// -----------------------------------------------------------------------------
// Credential Injector Config Callbacks - HTTP Callouts
// -----------------------------------------------------------------------------

envoy_dynamic_module_type_http_callout_init_result
envoy_dynamic_module_callback_credential_injector_config_http_callout(
    envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr,
    uint64_t* callout_id_out, envoy_dynamic_module_type_module_buffer cluster_name,
    envoy_dynamic_module_type_module_http_header* headers, size_t headers_size,
    envoy_dynamic_module_type_module_buffer body, uint64_t timeout_milliseconds) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
  }
  if (!isValidBuffer(cluster_name) || !isValidBuffer(body) ||
      (headers == nullptr && headers_size > 0)) {
    return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
  }

  Envoy::Http::RequestHeaderMapPtr header_map = Envoy::Http::RequestHeaderMapImpl::create();
  for (size_t i = 0; i < headers_size; ++i) {
    if ((headers[i].key_ptr == nullptr && headers[i].key_length > 0) ||
        (headers[i].value_ptr == nullptr && headers[i].value_length > 0)) {
      return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
    }
    const absl::string_view key_view =
        headers[i].key_length == 0 ? absl::string_view()
                                   : absl::string_view(headers[i].key_ptr, headers[i].key_length);
    const absl::string_view value_view =
        headers[i].value_length == 0
            ? absl::string_view()
            : absl::string_view(headers[i].value_ptr, headers[i].value_length);
    if (key_view.empty() || !::Envoy::Http::HeaderUtility::headerNameIsValid(key_view) ||
        !::Envoy::Http::HeaderUtility::headerValueIsValid(value_view)) {
      return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
    }
    header_map->addCopy(Envoy::Http::LowerCaseString(key_view), value_view);
  }

  if (header_map->Path() == nullptr || header_map->Method() == nullptr ||
      header_map->Host() == nullptr) {
    return envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders;
  }

  Envoy::Http::RequestMessagePtr message =
      std::make_unique<Envoy::Http::RequestMessageImpl>(std::move(header_map));
  if (body.length > 0) {
    message->body().add(toStringView(body));
  }

  return injectorConfig(config_envoy_ptr)
      ->sendHttpCallout(callout_id_out, toStringView(cluster_name), std::move(message),
                        timeout_milliseconds);
}

// -----------------------------------------------------------------------------
// Credential Injector Config Callbacks - Init Manager
// -----------------------------------------------------------------------------

void envoy_dynamic_module_callback_credential_injector_config_signal_init_complete(
    envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr) {
  auto* config = injectorConfig(config_envoy_ptr);
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    config->postSignalInitComplete();
    return;
  }
  config->signalInitComplete();
}

// -----------------------------------------------------------------------------
// Credential Injector Config Callbacks - Timers
// -----------------------------------------------------------------------------

envoy_dynamic_module_type_credential_injector_timer_module_ptr
envoy_dynamic_module_callback_credential_injector_config_timer_new(
    envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr) {
  auto* config = injectorConfig(config_envoy_ptr);
  auto* timer_wrapper = new DynamicModuleCredentialInjectorTimer(config->mainThreadDispatcher());
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return static_cast<void*>(timer_wrapper);
  }

  auto envoy_timer = config->mainThreadDispatcher().createTimer(
      [weak_config = config->weak_from_this(), timer_wrapper]() {
        if (auto config_shared = weak_config.lock()) {
          if (config_shared->in_module_config_ != nullptr &&
              config_shared->on_timer_fired_ != nullptr) {
            config_shared->on_timer_fired_(config_shared->thisAsVoidPtr(),
                                           config_shared->in_module_config_,
                                           static_cast<void*>(timer_wrapper));
          }
        }
      });
  timer_wrapper->setTimer(std::move(envoy_timer));
  return static_cast<void*>(timer_wrapper);
}

void envoy_dynamic_module_callback_credential_injector_timer_enable(
    envoy_dynamic_module_type_credential_injector_timer_module_ptr timer_ptr,
    uint64_t delay_milliseconds) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return;
  }
  if (timer_ptr == nullptr) {
    return;
  }
  Envoy::OptRef<Envoy::Event::Timer> timer =
      static_cast<DynamicModuleCredentialInjectorTimer*>(timer_ptr)->timer();
  if (timer.has_value()) {
    timer->enableTimer(std::chrono::milliseconds(delay_milliseconds));
  }
}

void envoy_dynamic_module_callback_credential_injector_timer_disable(
    envoy_dynamic_module_type_credential_injector_timer_module_ptr timer_ptr) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return;
  }
  if (timer_ptr == nullptr) {
    return;
  }
  Envoy::OptRef<Envoy::Event::Timer> timer =
      static_cast<DynamicModuleCredentialInjectorTimer*>(timer_ptr)->timer();
  if (timer.has_value()) {
    timer->disableTimer();
  }
}

bool envoy_dynamic_module_callback_credential_injector_timer_enabled(
    envoy_dynamic_module_type_credential_injector_timer_module_ptr timer_ptr) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  if (timer_ptr == nullptr) {
    return false;
  }
  Envoy::OptRef<Envoy::Event::Timer> timer =
      static_cast<DynamicModuleCredentialInjectorTimer*>(timer_ptr)->timer();
  return timer.has_value() && timer->enabled();
}

void envoy_dynamic_module_callback_credential_injector_timer_delete(
    envoy_dynamic_module_type_credential_injector_timer_module_ptr timer_ptr) {
  if (timer_ptr == nullptr) {
    return;
  }
  auto* timer = static_cast<DynamicModuleCredentialInjectorTimer*>(timer_ptr);
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    timer->mainThreadDispatcher().deleteInDispatcherThread(
        std::unique_ptr<const Envoy::Event::DispatcherThreadDeletable>(timer));
    return;
  }
  delete timer;
}

// -----------------------------------------------------------------------------
// Credential Injector Config Callbacks - File Watcher
// -----------------------------------------------------------------------------

bool envoy_dynamic_module_callback_credential_injector_config_file_watcher_add_watch(
    envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer path, uint32_t events) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG(absl::StrCat(__func__, " must be called on the main thread"));
    return false;
  }
  if (!isValidBuffer(path)) {
    return false;
  }
  return injectorConfig(config_envoy_ptr)->addFileWatch(toStringView(path), events);
}

// -----------------------------------------------------------------------------
// Credential Injector Config Callbacks - Stats / Counters
// -----------------------------------------------------------------------------

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_credential_injector_config_define_counter(
    envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name,
    envoy_dynamic_module_type_module_buffer* label_names, size_t label_names_length,
    size_t* counter_id_ptr) {
  auto* config = injectorConfig(config_envoy_ptr);
  if (config->stat_creation_frozen_.load(std::memory_order_acquire)) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  if (!isValidBuffer(name) || counter_id_ptr == nullptr ||
      (label_names == nullptr && label_names_length > 0)) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }

  Envoy::Stats::StatName main_stat_name = config->metrics().statNamePool().add(toStringView(name));

  if (label_names_length == 0) {
    Envoy::Stats::Counter& c =
        Envoy::Stats::Utility::counterFromStatNames(config->metrics().scope(), {main_stat_name});
    *counter_id_ptr = config->metrics().addCounter(MetricRegistry::CounterHandle(c));
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  Envoy::Stats::StatNameVec label_names_vec;
  label_names_vec.reserve(label_names_length);
  for (size_t i = 0; i < label_names_length; ++i) {
    if (!isValidBuffer(label_names[i])) {
      return envoy_dynamic_module_type_metrics_result_InvalidLabels;
    }
    label_names_vec.push_back(config->metrics().statNamePool().add(toStringView(label_names[i])));
  }
  *counter_id_ptr = config->metrics().addCounterVec(
      MetricRegistry::CounterVecHandle(main_stat_name, std::move(label_names_vec)));
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_credential_injector_config_increment_counter(
    envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto* config = injectorConfig(config_envoy_ptr);

  if (label_values_length == 0) {
    auto counter = config->metrics().getCounterById(id);
    if (!counter.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    counter->add(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  if (label_values == nullptr) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  auto counter = config->metrics().getCounterVecById(id);
  if (!counter.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != counter->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  for (size_t i = 0; i < label_values_length; ++i) {
    if (!isValidBuffer(label_values[i])) {
      return envoy_dynamic_module_type_metrics_result_InvalidLabels;
    }
  }
  Envoy::Stats::StatNameDynamicPool dynamic_pool(config->metrics().scope().symbolTable());
  auto tags = buildTagsForCredentialInjectorMetric(dynamic_pool, counter->labelNames(),
                                                   label_values, label_values_length);
  counter->add(config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

} // extern "C"
