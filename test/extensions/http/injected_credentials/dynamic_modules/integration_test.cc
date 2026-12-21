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

  void TearDown() override {
    if (codec_client_ != nullptr) {
      codec_client_->close();
      codec_client_.reset();
    }
    test_server_.reset();
    if (fake_token_connection_ != nullptr) {
      AssertionResult result = fake_token_connection_->waitForDisconnect();
      RELEASE_ASSERT(result, result.message());
      fake_token_connection_.reset();
    }
  }

  void createUpstreams() override {
    addFakeUpstream(Envoy::Http::CodecType::HTTP1);
    if (use_token_upstream_) {
      addFakeUpstream(token_upstream_codec_);
    }
  }

  envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter
  buildHttpFilter(const std::string& injector_name, const std::string& injector_config = "",
                  bool overwrite = false, bool allow_request_without_credential = false,
                  bool use_async_c_module = false) {
    const std::string& language = std::get<1>(GetParam());
    const std::string module_name =
        language == "rust"
            ? "credential_injector_integration_test"
            : (use_async_c_module ? "credential_injector_async_test" : "credential_injector_test");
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

  void addTokenCluster(bool http2) {
    use_token_upstream_ = true;
    token_upstream_codec_ = http2 ? Envoy::Http::CodecType::HTTP2 : Envoy::Http::CodecType::HTTP1;
    config_helper_.addConfigModifier(
        [this, http2](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          auto token_cluster = config_helper_.buildStaticCluster(
              "token_cluster", 0, Network::Test::getLoopbackAddressString(version_));
          if (http2) {
            ConfigHelper::setHttp2(token_cluster);
          } else {
            token_cluster.clear_typed_extension_protocol_options();
          }
          *bootstrap.mutable_static_resources()->add_clusters() = token_cluster;
        });
  }

  bool use_token_upstream_{false};
  Envoy::Http::CodecType token_upstream_codec_{Envoy::Http::CodecType::HTTP1};
  FakeHttpConnectionPtr fake_token_connection_;
  FakeStreamPtr token_request_;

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

TEST_P(DynamicModuleCredentialInjectorIntegrationTest, AsyncHttpCalloutHoldsInitAndInjectsToken) {
  addTokenCluster(/*http2=*/false);
  auto http_filter = buildHttpFilter("async_http_callout", "", /*overwrite=*/false,
                                     /*allow_request_without_credential=*/false,
                                     /*use_async_c_module=*/true);
  config_helper_.prependFilter(MessageUtil::getYamlStringFromMessage(http_filter));
  defer_listener_finalization_ = true;
  initialize();

  // Answer the initial HTTP callout that is holding Envoy's Init::Manager.
  ASSERT_TRUE(fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_token_connection_));
  ASSERT_TRUE(fake_token_connection_->waitForNewStream(*dispatcher_, token_request_));
  ASSERT_TRUE(token_request_->waitForEndStream(*dispatcher_));
  EXPECT_EQ("/token", token_request_->headers().getPathValue());
  token_request_->encodeHeaders(Envoy::Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  token_request_->encodeData("Bearer async-init-token", true);

  // Module calls signal_init_complete(), unblocking server initialization.
  test_server_->waitForGauge("server.state", testing::Eq(0));
  test_server_->waitUntilListenersReady();
  registerTestServerPorts({"http"});
  test_server_->waitForCounter("http.config_test.credential_injector.fetch_succeeded",
                               testing::Ge(1));

  // First request immediately receives the fetched credential.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  const auto auth = upstream_request_->headers().get(Envoy::Http::LowerCaseString("authorization"));
  ASSERT_EQ(1, auth.size());
  EXPECT_EQ("Bearer async-init-token", auth[0]->value().getStringView());

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

TEST_P(DynamicModuleCredentialInjectorIntegrationTest, UnaryGrpcHttp2CalloutWithTrailers) {
  addTokenCluster(/*http2=*/true);
  auto http_filter = buildHttpFilter("grpc_callout", "", /*overwrite=*/false,
                                     /*allow_request_without_credential=*/false,
                                     /*use_async_c_module=*/true);
  config_helper_.prependFilter(MessageUtil::getYamlStringFromMessage(http_filter));
  defer_listener_finalization_ = true;
  initialize();

  // Receive unary HTTP/2 gRPC callout on token_cluster.
  ASSERT_TRUE(fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_token_connection_));
  ASSERT_TRUE(fake_token_connection_->waitForNewStream(*dispatcher_, token_request_));
  ASSERT_TRUE(token_request_->waitForEndStream(*dispatcher_));
  EXPECT_EQ("POST", token_request_->headers().getMethodValue());
  EXPECT_EQ("/DecryptService/Decrypt", token_request_->headers().getPathValue());
  EXPECT_EQ("application/grpc", token_request_->headers().getContentTypeValue());
  EXPECT_EQ(9, token_request_->body().length());

  // Respond with HTTP/2 headers, 5-byte gRPC frame + plaintext credential, and grpc-status trailer.
  token_request_->encodeHeaders(
      Envoy::Http::TestResponseHeaderMapImpl{{":status", "200"},
                                             {"content-type", "application/grpc"}},
      false);
  const std::string grpc_body = std::string({0, 0, 0, 0, 21}) + "Bearer grpc-decrypted";
  token_request_->encodeData(grpc_body, false);
  token_request_->encodeTrailers(Envoy::Http::TestResponseTrailerMapImpl{{"grpc-status", "0"}});

  test_server_->waitForGauge("server.state", testing::Eq(0));
  test_server_->waitUntilListenersReady();
  registerTestServerPorts({"http"});
  test_server_->waitForCounter("http.config_test.credential_injector.fetch_succeeded",
                               testing::Ge(1));

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  const auto auth = upstream_request_->headers().get(Envoy::Http::LowerCaseString("authorization"));
  ASSERT_EQ(1, auth.size());
  EXPECT_EQ("Bearer grpc-decrypted", auth[0]->value().getStringView());

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

TEST_P(DynamicModuleCredentialInjectorIntegrationTest, TimerDrivenTokenRefresh) {
  addTokenCluster(/*http2=*/true);
  auto http_filter = buildHttpFilter("timer_refresh", "", /*overwrite=*/false,
                                     /*allow_request_without_credential=*/false,
                                     /*use_async_c_module=*/true);
  config_helper_.prependFilter(MessageUtil::getYamlStringFromMessage(http_filter));
  defer_listener_finalization_ = true;
  initialize();

  // Answer initial /token/v1 callout.
  ASSERT_TRUE(fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_token_connection_));
  ASSERT_TRUE(fake_token_connection_->waitForNewStream(*dispatcher_, token_request_));
  ASSERT_TRUE(token_request_->waitForEndStream(*dispatcher_));
  EXPECT_EQ("/token/v1", token_request_->headers().getPathValue());
  token_request_->encodeHeaders(Envoy::Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  token_request_->encodeData("Bearer token-v1", true);

  test_server_->waitUntilListenersReady();
  registerTestServerPorts({"http"});

  // Wait for the 50ms refresh timer to fire and issue /token/v2.
  FakeStreamPtr refresh_request;
  ASSERT_TRUE(fake_token_connection_->waitForNewStream(*dispatcher_, refresh_request));
  ASSERT_TRUE(refresh_request->waitForEndStream(*dispatcher_));
  EXPECT_EQ("/token/v2", refresh_request->headers().getPathValue());
  refresh_request->encodeHeaders(Envoy::Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  refresh_request->encodeData("Bearer token-v2", true);

  test_server_->waitForCounter("http.config_test.credential_injector.refresh_count",
                               testing::Ge(1));

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  const auto auth = upstream_request_->headers().get(Envoy::Http::LowerCaseString("authorization"));
  ASSERT_EQ(1, auth.size());
  EXPECT_EQ("Bearer token-v2", auth[0]->value().getStringView());

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

TEST_P(DynamicModuleCredentialInjectorIntegrationTest, FileWatcherRotatesCredential) {
  const std::string secret_path = TestEnvironment::writeStringToFileForTest(
      absl::StrCat("dm_cred_", std::get<1>(GetParam()), "_",
                   TestUtility::ipVersionToString(std::get<0>(GetParam())), ".txt"),
      "Bearer file-v1\n", false);

  auto http_filter = buildHttpFilter("file_watch", secret_path, /*overwrite=*/false,
                                     /*allow_request_without_credential=*/false,
                                     /*use_async_c_module=*/true);
  config_helper_.prependFilter(MessageUtil::getYamlStringFromMessage(http_filter));
  initialize();

  // First request gets initial credential from disk (with trailing newline stripped).
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  EXPECT_EQ("Bearer file-v1", upstream_request_->headers()
                                  .get(Envoy::Http::LowerCaseString("authorization"))[0]
                                  ->value()
                                  .getStringView());
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response1->waitForEndStream());
  EXPECT_EQ("200", response1->headers().getStatusValue());

  // Rotate the secret file on disk and wait for the file watcher callback.
  TestEnvironment::writeStringToFileForTest(secret_path, "Bearer file-v2\n", true);
  test_server_->waitForCounter("http.config_test.credential_injector.file_reloaded",
                               testing::Ge(1));

  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  EXPECT_EQ("Bearer file-v2", upstream_request_->headers()
                                  .get(Envoy::Http::LowerCaseString("authorization"))[0]
                                  ->value()
                                  .getStringView());
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ("200", response2->headers().getStatusValue());
}

} // namespace
} // namespace DynamicModules
} // namespace InjectedCredentials
} // namespace Http
} // namespace Extensions
} // namespace Envoy
