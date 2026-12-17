#pragma once

#include <memory>
#include <optional>
#include <string>

#include "envoy/http/header_map.h"

#include "source/common/common/logger.h"
#include "source/common/common/statusor.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"
#include "source/extensions/http/injected_credentials/common/credential.h"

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

/**
 * CredentialInjector implementation that delegates credential injection to a dynamic module.
 *
 * Exactly one instance is created per configured filter entry on the main thread, and it is owned
 * via shared_ptr by the filter configuration shared by every worker thread. Every member is
 * written once during construction before the object escapes the main thread.
 *
 * Note: symbol resolution and in-module config creation are done in the factory function
 * newDynamicModuleCredentialInjector() to provide graceful error handling. The constructor only
 * initializes basic members.
 */
class DynamicModuleCredentialInjector : public Common::CredentialInjector,
                                        public Logger::Loggable<Logger::Id::dynamic_modules> {
public:
  DynamicModuleCredentialInjector(absl::string_view injector_name,
                                  absl::string_view injector_config,
                                  Extensions::DynamicModules::DynamicModulePtr dynamic_module);

  ~DynamicModuleCredentialInjector() override;

  // Common::CredentialInjector
  absl::Status inject(::Envoy::Http::RequestHeaderMap& headers, bool overwrite) override;

  // The corresponding in-module credential injector configuration.
  envoy_dynamic_module_type_credential_injector_config_module_ptr in_module_config_{nullptr};

  // The function pointers resolved from the module. Both are guaranteed non-nullptr after
  // newDynamicModuleCredentialInjector() succeeds.
  OnCredentialInjectorConfigDestroyType on_config_destroy_{nullptr};
  OnCredentialInjectorInjectType on_inject_{nullptr};

private:
  // Prevent copy/move: the in-module configuration is destroyed exactly once by the destructor.
  DynamicModuleCredentialInjector(const DynamicModuleCredentialInjector&) = delete;
  DynamicModuleCredentialInjector& operator=(const DynamicModuleCredentialInjector&) = delete;

  friend absl::StatusOr<std::shared_ptr<DynamicModuleCredentialInjector>>
  newDynamicModuleCredentialInjector(absl::string_view injector_name,
                                     absl::string_view injector_config,
                                     Extensions::DynamicModules::DynamicModulePtr dynamic_module);

  const std::string injector_name_;
  const std::string injector_config_;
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
 * @return the new credential injector, a NotFoundError when a required ABI symbol is missing, or
 * an InvalidArgumentError when the in-module configuration failed to initialize. The caller maps
 * the status code onto the module_load_error and config_init_error counters respectively.
 */
absl::StatusOr<DynamicModuleCredentialInjectorSharedPtr>
newDynamicModuleCredentialInjector(absl::string_view injector_name,
                                   absl::string_view injector_config,
                                   Extensions::DynamicModules::DynamicModulePtr dynamic_module);

} // namespace DynamicModules
} // namespace InjectedCredentials
} // namespace Http
} // namespace Extensions
} // namespace Envoy
