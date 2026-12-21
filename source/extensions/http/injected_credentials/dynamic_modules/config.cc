#include "source/extensions/http/injected_credentials/dynamic_modules/config.h"

#include <string>
#include <utility>

#include "envoy/common/exception.h"
#include "envoy/registry/registry.h"

#include "source/common/protobuf/utility.h"
#include "source/extensions/dynamic_modules/dynamic_module_stats.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"
#include "source/extensions/http/injected_credentials/dynamic_modules/credential_injector.h"

#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Extensions {
namespace Http {
namespace InjectedCredentials {
namespace DynamicModules {

Common::CredentialInjectorSharedPtr
DynamicModuleCredentialInjectorFactory::createCredentialInjectorFromProtoTyped(
    const ProtoDynamicModuleCredentialInjector& proto_config, const std::string& stats_prefix,
    Server::Configuration::ServerFactoryContext& context, Init::Manager& init_manager) {
  const auto& injector_name = proto_config.credential_injector_name();
  const auto& module_config = proto_config.dynamic_module_config();

  // The credential injector is created synchronously with its filter configuration, so a remote
  // module cannot be fetched. Reject it even when cached so config behavior never depends on the
  // on-disk cache.
  if (module_config.has_module() && module_config.module().has_remote()) {
    Extensions::DynamicModules::incrementLoadFailure(
        context, injector_name, Extensions::DynamicModules::RemoteFetchErrorStat);
    throw EnvoyException("Dynamic module credential injector does not support remote module "
                         "sources");
  }

  auto load_result =
      Extensions::DynamicModules::newDynamicModuleByConfig(module_config, injector_name, context);
  if (!load_result.ok()) {
    throw EnvoyException(std::string(load_result.status().message()));
  }

  // Use knownAnyToBytes() to properly handle StringValue/BytesValue/Struct/TypedStruct types.
  std::string injector_config;
  if (proto_config.has_credential_injector_config()) {
    auto config_or_error = MessageUtil::knownAnyToBytes(proto_config.credential_injector_config());
    if (!config_or_error.ok()) {
      Extensions::DynamicModules::incrementLoadFailure(
          context, injector_name, Extensions::DynamicModules::ConfigInitErrorStat);
      throw EnvoyException(absl::StrCat("Failed to parse credential injector config: ",
                                        config_or_error.status().message()));
    }
    injector_config = std::move(config_or_error.value());
  }

  auto injector = newDynamicModuleCredentialInjector(
      injector_name, injector_config, std::move(load_result->loaded), stats_prefix,
      module_config.metrics_namespace(), context, init_manager);
  if (!injector.ok()) {
    // NotFound means a required ABI symbol was missing, which is a module-level problem.
    const absl::string_view leaf = absl::IsNotFound(injector.status())
                                       ? Extensions::DynamicModules::ModuleLoadErrorStat
                                       : Extensions::DynamicModules::ConfigInitErrorStat;
    Extensions::DynamicModules::incrementLoadFailure(context, injector_name, leaf);
    throw EnvoyException(
        absl::StrCat("Failed to create credential injector config: ", injector.status().message()));
  }

  return std::move(injector.value());
}

/**
 * Static registration for the dynamic modules credential injector. @see
 * NamedCredentialInjectorConfigFactory.
 */
REGISTER_FACTORY(
    DynamicModuleCredentialInjectorFactory,
    Envoy::Extensions::Http::InjectedCredentials::Common::NamedCredentialInjectorConfigFactory);

} // namespace DynamicModules
} // namespace InjectedCredentials
} // namespace Http
} // namespace Extensions
} // namespace Envoy
