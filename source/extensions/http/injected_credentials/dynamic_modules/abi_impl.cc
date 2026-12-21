#include "envoy/http/header_map.h"

#include "source/common/http/header_utility.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/abi_context_accessors.h"
#include "source/extensions/http/injected_credentials/dynamic_modules/credential_injector.h"

// NOLINT(namespace-envoy)

namespace {

using Envoy::makeOptRef;
using Envoy::Extensions::DynamicModules::ContextAccessor;
using Envoy::Extensions::DynamicModules::HeadersMapOptConstRef;
using Envoy::Extensions::Http::InjectedCredentials::DynamicModules::CredentialInjectorContext;

CredentialInjectorContext*
injectorContext(envoy_dynamic_module_type_credential_injector_context_envoy_ptr envoy_ptr) {
  return static_cast<CredentialInjectorContext*>(envoy_ptr);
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

} // extern "C"
