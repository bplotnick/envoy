#include "source/extensions/http/injected_credentials/dynamic_modules/credential_injector.h"

#include <optional>
#include <string>
#include <utility>

#include "source/common/common/assert.h"

namespace Envoy {
namespace Extensions {
namespace Http {
namespace InjectedCredentials {
namespace DynamicModules {

DynamicModuleCredentialInjector::DynamicModuleCredentialInjector(
    absl::string_view injector_name, absl::string_view injector_config,
    Extensions::DynamicModules::DynamicModulePtr dynamic_module)
    : injector_name_(injector_name), injector_config_(injector_config),
      dynamic_module_(std::move(dynamic_module)) {}

DynamicModuleCredentialInjector::~DynamicModuleCredentialInjector() {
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

absl::StatusOr<DynamicModuleCredentialInjectorSharedPtr>
newDynamicModuleCredentialInjector(absl::string_view injector_name,
                                   absl::string_view injector_config,
                                   Extensions::DynamicModules::DynamicModulePtr dynamic_module) {
  ASSERT_IS_MAIN_OR_TEST_THREAD();

  // A missing ABI symbol is a module-level problem, so it is reported as NotFound and the caller
  // counts it as module_load_error rather than config_init_error.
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

  auto injector = std::make_shared<DynamicModuleCredentialInjector>(injector_name, injector_config,
                                                                    std::move(dynamic_module));
  injector->on_config_destroy_ = on_config_destroy.value();
  injector->on_inject_ = on_inject.value();

  envoy_dynamic_module_type_envoy_buffer name_buf = {.ptr = injector->injector_name_.data(),
                                                     .length = injector->injector_name_.size()};
  envoy_dynamic_module_type_envoy_buffer config_buf = {.ptr = injector->injector_config_.data(),
                                                       .length = injector->injector_config_.size()};
  injector->in_module_config_ =
      (*on_config_new.value())(static_cast<void*>(injector.get()), name_buf, config_buf);

  if (injector->in_module_config_ == nullptr) {
    return absl::InvalidArgumentError(
        "Failed to initialize dynamic module credential injector config");
  }
  return injector;
}

} // namespace DynamicModules
} // namespace InjectedCredentials
} // namespace Http
} // namespace Extensions
} // namespace Envoy
