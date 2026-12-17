#pragma once

#include "envoy/extensions/http/injected_credentials/dynamic_modules/v3/dynamic_modules.pb.h"
#include "envoy/extensions/http/injected_credentials/dynamic_modules/v3/dynamic_modules.pb.validate.h"

#include "source/extensions/http/injected_credentials/common/factory_base.h"

namespace Envoy {
namespace Extensions {
namespace Http {
namespace InjectedCredentials {
namespace DynamicModules {

using ProtoDynamicModuleCredentialInjector = envoy::extensions::http::injected_credentials::
    dynamic_modules::v3::DynamicModuleCredentialInjector;

class DynamicModuleCredentialInjectorFactory
    : public Common::CredentialInjectorFactoryBase<ProtoDynamicModuleCredentialInjector> {
public:
  DynamicModuleCredentialInjectorFactory()
      : CredentialInjectorFactoryBase("envoy.http.injected_credentials.dynamic_modules") {}

private:
  Common::CredentialInjectorSharedPtr createCredentialInjectorFromProtoTyped(
      const ProtoDynamicModuleCredentialInjector& config, const std::string& stats_prefix,
      Server::Configuration::ServerFactoryContext& context, Init::Manager& init_manager) override;
};

DECLARE_FACTORY(DynamicModuleCredentialInjectorFactory);

} // namespace DynamicModules
} // namespace InjectedCredentials
} // namespace Http
} // namespace Extensions
} // namespace Envoy
