#include <filesystem>
#include <tuple>

#include "envoy/extensions/filters/http/credential_injector/v3/credential_injector.pb.h"
#include "envoy/extensions/filters/http/router/v3/router.pb.h"
#include "envoy/extensions/filters/http/upstream_codec/v3/upstream_codec.pb.h"
#include "envoy/extensions/http/injected_credentials/dynamic_modules/v3/dynamic_modules.pb.h"

#include "test/extensions/dynamic_modules/util.h"
#include "test/integration/http_integration.h"
#include "test/test_common/environment.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Http {
namespace InjectedCredentials {
namespace DynamicModules {
namespace {

using IntegrationTestParams = std::tuple<Network::Address::IpVersion, std::string>;

std::string paramsToString(const testing::TestParamInfo<IntegrationTestParams>& params) {
  return absl::StrCat(TestUtility::ipVersionToString(std::get<0>(params.param)), "_",
                      std::get<1>(params.param));
}

class DynamicModuleCredentialInjectorIntegrationTest
    : public testing::TestWithParam<IntegrationTestParams>,
      public HttpIntegrationTest {
public:
  DynamicModuleCredentialInjectorIntegrationTest()
      : HttpIntegrationTest(Envoy::Http::CodecType::HTTP1, std::get<0>(GetParam())) {}

  envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter
  buildHttpFilter(const std::string& injector_name, const std::string& injector_config = "",
                  bool overwrite = false, bool allow_request_without_credential = false) {
    const std::string& language = std::get<1>(GetParam());
    const std::string module_name =
        language == "rust" ? "credential_injector_integration_test" : "credential_injector_test";
    const std::string shared_object_path =
        Extensions::DynamicModules::testSharedObjectPath(module_name, language);
    TestEnvironment::setEnvVar("ENVOY_DYNAMIC_MODULES_SEARCH_PATH",
                               std::filesystem::path(shared_object_path).parent_path().string(), 1);

    envoy::extensions::http::injected_credentials::dynamic_modules::v3::
        DynamicModuleCredentialInjector dm_config;
    dm_config.mutable_dynamic_module_config()->set_name(module_name);
    dm_config.mutable_dynamic_module_config()->set_do_not_close(true);
    dm_config.set_credential_injector_name(injector_name);
    if (!injector_config.empty()) {
      Protobuf::StringValue value;
      value.set_value(injector_config);
      EXPECT_TRUE(dm_config.mutable_credential_injector_config()->PackFrom(value));
    }

    envoy::extensions::filters::http::credential_injector::v3::CredentialInjector filter_proto;
    filter_proto.set_overwrite(overwrite);
    filter_proto.set_allow_request_without_credential(allow_request_without_credential);
    filter_proto.mutable_credential()->set_name("envoy.http.injected_credentials.dynamic_modules");
    EXPECT_TRUE(filter_proto.mutable_credential()->mutable_typed_config()->PackFrom(dm_config));

    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter http_filter;
    http_filter.set_name("envoy.filters.http.credential_injector");
    EXPECT_TRUE(http_filter.mutable_typed_config()->PackFrom(filter_proto));
    return http_filter;
  }

  void initializeWithInjector(const std::string& injector_name,
                              const std::string& injector_config = "", bool overwrite = false,
                              bool allow_request_without_credential = false) {
    auto http_filter = buildHttpFilter(injector_name, injector_config, overwrite,
                                       allow_request_without_credential);
    config_helper_.prependFilter(MessageUtil::getYamlStringFromMessage(http_filter));
    initialize();
  }

  void initializeWithUpstreamInjector(const std::string& injector_name,
                                      const std::string& injector_config = "",
                                      bool overwrite = false,
                                      bool allow_request_without_credential = false) {
    auto http_filter = buildHttpFilter(injector_name, injector_config, overwrite,
                                       allow_request_without_credential);
    config_helper_.addConfigModifier(
        [http_filter](
            envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
                hcm) {
          auto& router_filter = *hcm.mutable_http_filters()->rbegin();
          ASSERT_EQ(router_filter.name(), "envoy.filters.http.router");
          envoy::extensions::filters::http::router::v3::Router router_config;
          if (router_filter.has_typed_config()) {
            std::ignore = router_filter.typed_config().UnpackTo(&router_config);
          }
          *router_config.add_upstream_http_filters() = http_filter;

          auto* codec_filter = router_config.add_upstream_http_filters();
          codec_filter->set_name("envoy.filters.http.upstream_codec");
          envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec codec_config;
          std::ignore = codec_filter->mutable_typed_config()->PackFrom(codec_config);

          std::ignore = router_filter.mutable_typed_config()->PackFrom(router_config);
        });
    initialize();
  }
};

INSTANTIATE_TEST_SUITE_P(
    IpVersionsAndLanguages, DynamicModuleCredentialInjectorIntegrationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                     testing::Values("c", "rust")),
    paramsToString);

TEST_P(DynamicModuleCredentialInjectorIntegrationTest, InjectCredential) {
  initializeWithInjector("inject", "Bearer dynamic-token");
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  const auto auth = upstream_request_->headers().get(Envoy::Http::LowerCaseString("authorization"));
  ASSERT_EQ(1, auth.size());
  EXPECT_EQ("Bearer dynamic-token", auth[0]->value().getStringView());

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(1UL, test_server_->counter("http.config_test.credential_injector.injected")->value());
}

TEST_P(DynamicModuleCredentialInjectorIntegrationTest, CredentialAlreadyExistsOverwriteFalse) {
  initializeWithInjector("inject", "Bearer new-token", /*overwrite=*/false);
  codec_client_ = makeHttpConnection(lookupPort("http"));

  Envoy::Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                        {":path", "/test"},
                                                        {":scheme", "http"},
                                                        {":authority", "host"},
                                                        {"authorization", "Bearer existing-token"}};
  auto response = codec_client_->makeHeaderOnlyRequest(request_headers);
  waitForNextUpstreamRequest();

  const auto auth = upstream_request_->headers().get(Envoy::Http::LowerCaseString("authorization"));
  ASSERT_EQ(1, auth.size());
  EXPECT_EQ("Bearer existing-token", auth[0]->value().getStringView());

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(1UL,
            test_server_->counter("http.config_test.credential_injector.already_exists")->value());
}

TEST_P(DynamicModuleCredentialInjectorIntegrationTest, CredentialAlreadyExistsOverwriteTrue) {
  initializeWithInjector("inject", "Bearer overwritten-token", /*overwrite=*/true);
  codec_client_ = makeHttpConnection(lookupPort("http"));

  Envoy::Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                        {":path", "/test"},
                                                        {":scheme", "http"},
                                                        {":authority", "host"},
                                                        {"authorization", "Bearer existing-token"}};
  auto response = codec_client_->makeHeaderOnlyRequest(request_headers);
  waitForNextUpstreamRequest();

  const auto auth = upstream_request_->headers().get(Envoy::Http::LowerCaseString("authorization"));
  ASSERT_EQ(1, auth.size());
  EXPECT_EQ("Bearer overwritten-token", auth[0]->value().getStringView());

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(1UL, test_server_->counter("http.config_test.credential_injector.injected")->value());
}

TEST_P(DynamicModuleCredentialInjectorIntegrationTest, FailedInjectionReturns401) {
  initializeWithInjector("fail_with_error", "token fetch failed", /*overwrite=*/false,
                         /*allow_request_without_credential=*/false);
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("401", response->headers().getStatusValue());
  EXPECT_EQ("Failed to inject credential.", response->body());
  EXPECT_EQ(1UL, test_server_->counter("http.config_test.credential_injector.failed")->value());
}

TEST_P(DynamicModuleCredentialInjectorIntegrationTest, FailedInjectionAllowedWhenConfigured) {
  initializeWithInjector("fail_no_error", "", /*overwrite=*/false,
                         /*allow_request_without_credential=*/true);
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  EXPECT_TRUE(
      upstream_request_->headers().get(Envoy::Http::LowerCaseString("authorization")).empty());

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(1UL, test_server_->counter("http.config_test.credential_injector.failed")->value());
}

TEST_P(DynamicModuleCredentialInjectorIntegrationTest, HeaderInspectionAndMutation) {
  initializeWithInjector("header_ops", "Bearer ops-token");
  codec_client_ = makeHttpConnection(lookupPort("http"));

  Envoy::Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"},     {":path", "/test"},       {":scheme", "http"},
      {":authority", "host"}, {"x-test-input", "echo"}, {"x-remove-me", "gone"}};
  auto response = codec_client_->makeHeaderOnlyRequest(request_headers);
  waitForNextUpstreamRequest();

  const auto& headers = upstream_request_->headers();
  EXPECT_EQ("Bearer ops-token",
            headers.get(Envoy::Http::LowerCaseString("authorization"))[0]->value().getStringView());
  EXPECT_EQ("echo", headers.get(Envoy::Http::LowerCaseString("x-dynamic-module-echo"))[0]
                        ->value()
                        .getStringView());
  EXPECT_EQ(2, headers.get(Envoy::Http::LowerCaseString("x-dynamic-module-added")).size());
  EXPECT_TRUE(headers.get(Envoy::Http::LowerCaseString("x-remove-me")).empty());

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

TEST_P(DynamicModuleCredentialInjectorIntegrationTest, AlreadyExistsWithOverwriteTrueFailsClosed) {
  initializeWithInjector("always_already_exists", "", /*overwrite=*/true,
                         /*allow_request_without_credential=*/false);
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("401", response->headers().getStatusValue());
  EXPECT_EQ(1UL, test_server_->counter("http.config_test.credential_injector.failed")->value());
}

TEST_P(DynamicModuleCredentialInjectorIntegrationTest, UpstreamHttpFilterInjectCredential) {
  initializeWithUpstreamInjector("inject", "Bearer upstream-token");
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  const auto auth = upstream_request_->headers().get(Envoy::Http::LowerCaseString("authorization"));
  ASSERT_EQ(1, auth.size());
  EXPECT_EQ("Bearer upstream-token", auth[0]->value().getStringView());

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

TEST_P(DynamicModuleCredentialInjectorIntegrationTest,
       UpstreamHttpFilterFailedInjectionReturns401) {
  initializeWithUpstreamInjector("fail_with_error", "upstream token failed", /*overwrite=*/false,
                                 /*allow_request_without_credential=*/false);
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("401", response->headers().getStatusValue());
  EXPECT_EQ("Failed to inject credential.", response->body());
}

} // namespace
} // namespace DynamicModules
} // namespace InjectedCredentials
} // namespace Http
} // namespace Extensions
} // namespace Envoy
