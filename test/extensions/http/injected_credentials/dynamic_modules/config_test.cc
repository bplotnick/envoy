#include <filesystem>

#include "envoy/common/exception.h"
#include "envoy/extensions/http/injected_credentials/dynamic_modules/v3/dynamic_modules.pb.h"
#include "envoy/registry/registry.h"

#include "source/common/common/fmt.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/dynamic_modules/dynamic_module_stats.h"
#include "source/extensions/http/injected_credentials/dynamic_modules/config.h"

#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/init/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Http {
namespace InjectedCredentials {
namespace DynamicModules {
namespace {

using ::Envoy::Extensions::DynamicModules::failureCounter;
using ProtoConfig = envoy::extensions::http::injected_credentials::dynamic_modules::v3::
    DynamicModuleCredentialInjector;

ProtoConfig protoConfig(absl::string_view module_name, absl::string_view injector_name) {
  const std::string yaml = fmt::format(R"EOF(
dynamic_module_config:
  name: {}
  do_not_close: true
credential_injector_name: {}
)EOF",
                                       module_name, injector_name);
  ProtoConfig proto_config;
  TestUtility::loadFromYaml(yaml, proto_config);
  return proto_config;
}

class DynamicModuleCredentialInjectorFactoryTest : public testing::Test {
public:
  DynamicModuleCredentialInjectorFactoryTest() {
    const std::string shared_object_dir =
        std::filesystem::path(
            Extensions::DynamicModules::testSharedObjectPath("credential_injector_no_op", "c"))
            .parent_path()
            .string();
    TestEnvironment::setEnvVar("ENVOY_DYNAMIC_MODULES_SEARCH_PATH", shared_object_dir, 1);
  }

  Stats::Scope& serverScope() { return context_.serverScope(); }

  Common::CredentialInjectorSharedPtr create(const ProtoConfig& proto_config) {
    return factory_.createCredentialInjectorFromProto(proto_config, "test.", context_,
                                                      init_manager_);
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<Init::MockManager> init_manager_;
  DynamicModuleCredentialInjectorFactory factory_;
};

TEST_F(DynamicModuleCredentialInjectorFactoryTest, FactoryName) {
  EXPECT_EQ("envoy.http.injected_credentials.dynamic_modules", factory_.name());
}

TEST_F(DynamicModuleCredentialInjectorFactoryTest, Category) {
  EXPECT_EQ("envoy.http.injected_credentials", factory_.category());
}

TEST_F(DynamicModuleCredentialInjectorFactoryTest, CreateEmptyConfigProto) {
  auto proto = factory_.createEmptyConfigProto();
  ASSERT_NE(nullptr, proto);
  EXPECT_NE(nullptr, dynamic_cast<ProtoConfig*>(proto.get()));
}

TEST_F(DynamicModuleCredentialInjectorFactoryTest, FactoryRegistration) {
  auto* registered =
      Registry::FactoryRegistry<Common::NamedCredentialInjectorConfigFactory>::getFactory(
          "envoy.http.injected_credentials.dynamic_modules");
  ASSERT_NE(nullptr, registered);
  EXPECT_EQ(factory_.name(), registered->name());
}

TEST_F(DynamicModuleCredentialInjectorFactoryTest, ValidConfig) {
  auto injector = create(protoConfig("credential_injector_no_op", "test_injector"));
  EXPECT_NE(nullptr, injector);
  EXPECT_EQ(0, failureCounter(serverScope(), Extensions::DynamicModules::ModuleLoadErrorStat,
                              "test_injector"));
  EXPECT_EQ(0, failureCounter(serverScope(), Extensions::DynamicModules::ConfigInitErrorStat,
                              "test_injector"));
}

TEST_F(DynamicModuleCredentialInjectorFactoryTest, ValidConfigWithLocalFile) {
  const std::string path =
      Extensions::DynamicModules::testSharedObjectPath("credential_injector_no_op", "c");
  const std::string yaml = fmt::format(R"EOF(
dynamic_module_config:
  module:
    local:
      filename: {}
  do_not_close: true
credential_injector_name: test_injector
)EOF",
                                       path);
  ProtoConfig proto_config;
  TestUtility::loadFromYaml(yaml, proto_config);
  EXPECT_NE(nullptr, create(proto_config));
}

TEST_F(DynamicModuleCredentialInjectorFactoryTest, ValidConfigWithInjectorConfig) {
  auto proto_config = protoConfig("credential_injector_test", "inject");
  Protobuf::StringValue value;
  value.set_value("Bearer my-token");
  ASSERT_TRUE(proto_config.mutable_credential_injector_config()->PackFrom(value));
  EXPECT_NE(nullptr, create(proto_config));
}

TEST_F(DynamicModuleCredentialInjectorFactoryTest, RemoteSourceRejected) {
  const std::string yaml = R"EOF(
dynamic_module_config:
  module:
    remote:
      http_uri:
        uri: https://example.com/libcredential_injector_no_op.so
        cluster: some_cluster
        timeout: 5s
      sha256: "0000000000000000000000000000000000000000000000000000000000000000"
credential_injector_name: test_injector
)EOF";
  ProtoConfig proto_config;
  TestUtility::loadFromYaml(yaml, proto_config);
  EXPECT_THROW_WITH_REGEX(create(proto_config), EnvoyException, "remote module sources");
  EXPECT_EQ(1, failureCounter(serverScope(), Extensions::DynamicModules::RemoteFetchErrorStat,
                              "test_injector"));
}

TEST_F(DynamicModuleCredentialInjectorFactoryTest, InvalidModule) {
  EXPECT_THROW_WITH_REGEX(create(protoConfig("nonexistent_module", "test_injector")),
                          EnvoyException, "Failed to load");
  EXPECT_EQ(1, failureCounter(serverScope(), Extensions::DynamicModules::ModuleLoadErrorStat,
                              "test_injector"));
}

TEST_F(DynamicModuleCredentialInjectorFactoryTest, MissingConfigNew) {
  EXPECT_THROW_WITH_REGEX(
      create(protoConfig("credential_injector_missing_config_new", "test_injector")),
      EnvoyException, "envoy_dynamic_module_on_credential_injector_config_new");
  EXPECT_EQ(1, failureCounter(serverScope(), Extensions::DynamicModules::ModuleLoadErrorStat,
                              "test_injector"));
  EXPECT_EQ(0, failureCounter(serverScope(), Extensions::DynamicModules::ConfigInitErrorStat,
                              "test_injector"));
}

TEST_F(DynamicModuleCredentialInjectorFactoryTest, MissingConfigDestroy) {
  EXPECT_THROW_WITH_REGEX(
      create(protoConfig("credential_injector_missing_config_destroy", "test_injector")),
      EnvoyException, "envoy_dynamic_module_on_credential_injector_config_destroy");
  EXPECT_EQ(1, failureCounter(serverScope(), Extensions::DynamicModules::ModuleLoadErrorStat,
                              "test_injector"));
}

TEST_F(DynamicModuleCredentialInjectorFactoryTest, MissingInject) {
  EXPECT_THROW_WITH_REGEX(
      create(protoConfig("credential_injector_missing_inject", "test_injector")), EnvoyException,
      "envoy_dynamic_module_on_credential_injector_inject");
  EXPECT_EQ(1, failureCounter(serverScope(), Extensions::DynamicModules::ModuleLoadErrorStat,
                              "test_injector"));
}

TEST_F(DynamicModuleCredentialInjectorFactoryTest, ConfigNewReturnsNull) {
  EXPECT_THROW_WITH_REGEX(
      create(protoConfig("credential_injector_config_new_fail", "test_injector")), EnvoyException,
      "Failed to initialize dynamic module credential injector config");
  EXPECT_EQ(1, failureCounter(serverScope(), Extensions::DynamicModules::ConfigInitErrorStat,
                              "test_injector"));
  EXPECT_EQ(0, failureCounter(serverScope(), Extensions::DynamicModules::ModuleLoadErrorStat,
                              "test_injector"));
}

TEST_F(DynamicModuleCredentialInjectorFactoryTest, MalformedInjectorConfig) {
  auto proto_config = protoConfig("credential_injector_no_op", "test_injector");
  auto* any = proto_config.mutable_credential_injector_config();
  any->set_type_url("type.googleapis.com/google.protobuf.StringValue");
  any->set_value("ÿÿÿÿ");
  EXPECT_THROW_WITH_REGEX(create(proto_config), EnvoyException,
                          "Failed to parse credential injector config");
  EXPECT_EQ(1, failureCounter(serverScope(), Extensions::DynamicModules::ConfigInitErrorStat,
                              "test_injector"));
}

} // namespace
} // namespace DynamicModules
} // namespace InjectedCredentials
} // namespace Http
} // namespace Extensions
} // namespace Envoy
