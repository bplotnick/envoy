#include <thread>
#include <vector>

#include "source/common/http/message_impl.h"
#include "source/extensions/http/injected_credentials/dynamic_modules/credential_injector.h"

#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/filesystem/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/init/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/upstream/thread_local_cluster.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Http {
namespace InjectedCredentials {
namespace DynamicModules {
namespace {

using ::Envoy::StatusHelpers::IsOk;
using ::testing::_;
using ::testing::Invoke;
using ::testing::Return;

class DynamicModuleCredentialInjectorTest : public testing::Test {
public:
  Extensions::DynamicModules::DynamicModulePtr loadModule(const std::string& name) {
    auto module = Extensions::DynamicModules::newDynamicModule(
        Extensions::DynamicModules::testSharedObjectPath(name, "c"), /*do_not_close=*/true);
    EXPECT_THAT(module.status(), IsOk());
    return std::move(module.value());
  }

  absl::StatusOr<DynamicModuleCredentialInjectorSharedPtr>
  newFrom(const std::string& module_name, absl::string_view injector_name = "inject",
          absl::string_view config = "",
          absl::string_view stats_prefix = "http.test.credential_injector.",
          absl::string_view metrics_namespace = "") {
    return newDynamicModuleCredentialInjector(injector_name, config, loadModule(module_name),
                                              stats_prefix, metrics_namespace, context_,
                                              init_manager_);
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<Init::MockManager> init_manager_;
};

TEST_F(DynamicModuleCredentialInjectorTest, MissingSymbolIsNotFound) {
  for (const auto& [module, symbol] : std::vector<std::pair<std::string, std::string>>{
           {"credential_injector_missing_config_new",
            "envoy_dynamic_module_on_credential_injector_config_new"},
           {"credential_injector_missing_config_destroy",
            "envoy_dynamic_module_on_credential_injector_config_destroy"},
           {"credential_injector_missing_inject",
            "envoy_dynamic_module_on_credential_injector_inject"}}) {
    auto result = newFrom(module);
    ASSERT_FALSE(result.ok()) << module;
    EXPECT_TRUE(absl::IsNotFound(result.status())) << module;
    EXPECT_THAT(std::string(result.status().message()), testing::HasSubstr(symbol));
  }
}

TEST_F(DynamicModuleCredentialInjectorTest, ConfigNewNullIsInvalidArgument) {
  auto result = newFrom("credential_injector_config_new_fail");
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(absl::IsInvalidArgument(result.status()));
}

TEST_F(DynamicModuleCredentialInjectorTest, InjectSucceeds) {
  auto injector = newFrom("credential_injector_test", "inject", "Bearer secret-123");
  ASSERT_THAT(injector.status(), IsOk());

  Envoy::Http::TestRequestHeaderMapImpl headers{{":method", "GET"}};
  EXPECT_THAT(injector.value()->inject(headers, /*overwrite=*/false), IsOk());
  EXPECT_EQ("Bearer secret-123", headers.get_("authorization"));
}

TEST_F(DynamicModuleCredentialInjectorTest, InjectAlreadyExistsWhenOverwriteFalse) {
  auto injector = newFrom("credential_injector_test", "inject", "Bearer new-token");
  ASSERT_THAT(injector.status(), IsOk());

  Envoy::Http::TestRequestHeaderMapImpl headers{{":method", "GET"},
                                                {"authorization", "Bearer existing"}};
  const absl::Status status = injector.value()->inject(headers, /*overwrite=*/false);
  EXPECT_TRUE(absl::IsAlreadyExists(status));
  EXPECT_EQ("Bearer existing", headers.get_("authorization"));
}

TEST_F(DynamicModuleCredentialInjectorTest, InjectOverwritesWhenOverwriteTrue) {
  auto injector = newFrom("credential_injector_test", "inject", "Bearer new-token");
  ASSERT_THAT(injector.status(), IsOk());

  Envoy::Http::TestRequestHeaderMapImpl headers{{":method", "GET"},
                                                {"authorization", "Bearer existing"}};
  EXPECT_THAT(injector.value()->inject(headers, /*overwrite=*/true), IsOk());
  EXPECT_EQ("Bearer new-token", headers.get_("authorization"));
}

TEST_F(DynamicModuleCredentialInjectorTest, AlreadyExistsWhenOverwriteTrueTreatedAsFailure) {
  auto injector = newFrom("credential_injector_test", "always_already_exists");
  ASSERT_THAT(injector.status(), IsOk());

  Envoy::Http::TestRequestHeaderMapImpl headers{{":method", "GET"}};
  const absl::Status status = injector.value()->inject(headers, /*overwrite=*/true);
  EXPECT_TRUE(absl::IsInternal(status));
  EXPECT_THAT(std::string(status.message()), testing::HasSubstr("overwrite is true"));
}

TEST_F(DynamicModuleCredentialInjectorTest, FailWithErrorDetails) {
  auto injector = newFrom("credential_injector_test", "fail_with_error", "vault token expired");
  ASSERT_THAT(injector.status(), IsOk());

  Envoy::Http::TestRequestHeaderMapImpl headers{{":method", "GET"}};
  const absl::Status status = injector.value()->inject(headers, /*overwrite=*/false);
  EXPECT_TRUE(absl::IsInternal(status));
  EXPECT_EQ("vault token expired", status.message());
}

TEST_F(DynamicModuleCredentialInjectorTest, FailWithoutErrorDetails) {
  auto injector = newFrom("credential_injector_test", "fail_no_error");
  ASSERT_THAT(injector.status(), IsOk());

  Envoy::Http::TestRequestHeaderMapImpl headers{{":method", "GET"}};
  const absl::Status status = injector.value()->inject(headers, /*overwrite=*/false);
  EXPECT_TRUE(absl::IsInternal(status));
  EXPECT_EQ("Failed to inject credential", status.message());
}

TEST_F(DynamicModuleCredentialInjectorTest, UnknownResultTreatedAsFailure) {
  auto injector = newFrom("credential_injector_test", "unknown_result");
  ASSERT_THAT(injector.status(), IsOk());

  Envoy::Http::TestRequestHeaderMapImpl headers{{":method", "GET"}};
  const absl::Status status = injector.value()->inject(headers, /*overwrite=*/false);
  EXPECT_TRUE(absl::IsInternal(status));
  EXPECT_THAT(std::string(status.message()), testing::HasSubstr("unknown result"));
}

TEST_F(DynamicModuleCredentialInjectorTest, HeaderOps) {
  auto injector = newFrom("credential_injector_test", "header_ops", "Bearer ops-token");
  ASSERT_THAT(injector.status(), IsOk());

  Envoy::Http::TestRequestHeaderMapImpl headers{
      {":method", "GET"}, {"x-test-input", "hello"}, {"x-remove-me", "bye"}};
  EXPECT_THAT(injector.value()->inject(headers, /*overwrite=*/false), IsOk());

  EXPECT_EQ("Bearer ops-token", headers.get_("authorization"));
  EXPECT_EQ("hello", headers.get_("x-dynamic-module-echo"));
  EXPECT_EQ(2, headers.get(Envoy::Http::LowerCaseString("x-dynamic-module-added")).size());
  EXPECT_TRUE(headers.get(Envoy::Http::LowerCaseString("x-remove-me")).empty());
}

TEST_F(DynamicModuleCredentialInjectorTest, InjectIsConcurrent) {
  auto injector = newFrom("credential_injector_test", "header_ops", "Bearer concurrent");
  ASSERT_THAT(injector.status(), IsOk());

  constexpr int thread_count = 8;
  std::vector<Envoy::Http::TestRequestHeaderMapImpl> header_maps;
  header_maps.reserve(thread_count);
  for (int i = 0; i < thread_count; i++) {
    header_maps.push_back(Envoy::Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                                                {"x-test-input", absl::StrCat(i)}});
  }

  std::vector<std::thread> threads;
  threads.reserve(thread_count);
  for (int i = 0; i < thread_count; i++) {
    threads.emplace_back([&injector, &header_maps, i]() {
      EXPECT_THAT(injector.value()->inject(header_maps[i], /*overwrite=*/false), IsOk());
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  for (int i = 0; i < thread_count; i++) {
    EXPECT_EQ("Bearer concurrent", header_maps[i].get_("authorization"));
    EXPECT_EQ(absl::StrCat(i), header_maps[i].get_("x-dynamic-module-echo"));
  }
}

TEST_F(DynamicModuleCredentialInjectorTest, AsyncInitHoldsInitTargetUntilCalloutCompletes) {
  bool ready_called = false;
  Init::WatcherImpl target_watcher("test", [&]() { ready_called = true; });
  const Init::Target* added_target = nullptr;
  EXPECT_CALL(init_manager_, state()).WillRepeatedly(Return(Init::Manager::State::Uninitialized));
  EXPECT_CALL(init_manager_, add(_)).WillOnce(Invoke([&](const Init::Target& target) {
    added_target = &target;
  }));

  auto injector = newFrom("credential_injector_async_test", "async_http_callout", "",
                          "http.test.credential_injector.");
  ASSERT_THAT(injector.status(), IsOk());
  ASSERT_NE(nullptr, added_target);

  // Set up mock cluster for the callout issued inside on_init.
  NiceMock<Upstream::MockThreadLocalCluster> tl_cluster;
  EXPECT_CALL(context_.cluster_manager_, getThreadLocalCluster("token_cluster"))
      .WillOnce(Return(&tl_cluster));
  Envoy::Http::MockAsyncClientRequest request(&tl_cluster.async_client_);
  Envoy::Http::AsyncClient::Callbacks* captured_cb = nullptr;
  EXPECT_CALL(tl_cluster.async_client_, send_(_, _, _))
      .WillOnce(Invoke([&](Envoy::Http::RequestMessagePtr&, Envoy::Http::AsyncClient::Callbacks& cb,
                           const Envoy::Http::AsyncClient::RequestOptions&) {
        captured_cb = &cb;
        return &request;
      }));

  // Initializing the target must NOT call ready() yet because on_init returned false.
  auto handle = added_target->createHandle("test");
  handle->initialize(target_watcher);
  ASSERT_NE(nullptr, captured_cb);
  EXPECT_FALSE(ready_called);

  // Complete the callout; module should store token, increment counter, and call ready().
  Envoy::Http::ResponseHeaderMapPtr resp_headers(
      new Envoy::Http::TestResponseHeaderMapImpl({{":status", "200"}}));
  Envoy::Http::ResponseMessagePtr response(
      new Envoy::Http::ResponseMessageImpl(std::move(resp_headers)));
  response->body().add("Bearer fetched-1");
  captured_cb->onSuccess(request, std::move(response));
  EXPECT_TRUE(ready_called);

  Envoy::Http::TestRequestHeaderMapImpl req_headers{{":method", "GET"}};
  EXPECT_THAT(injector.value()->inject(req_headers, /*overwrite=*/false), IsOk());
  EXPECT_EQ("Bearer fetched-1", req_headers.get_("authorization"));
  EXPECT_EQ(1UL, context_.store_.counter("http.test.credential_injector.fetch_succeeded").value());
}

TEST_F(DynamicModuleCredentialInjectorTest, GrpcCalloutDeliversTrailersAndMetricsNamespace) {
  EXPECT_CALL(init_manager_, state()).WillRepeatedly(Return(Init::Manager::State::Initialized));

  NiceMock<Upstream::MockThreadLocalCluster> tl_cluster;
  EXPECT_CALL(context_.cluster_manager_, getThreadLocalCluster("token_cluster"))
      .WillOnce(Return(&tl_cluster));
  Envoy::Http::MockAsyncClientRequest request(&tl_cluster.async_client_);
  Envoy::Http::AsyncClient::Callbacks* captured_cb = nullptr;
  EXPECT_CALL(tl_cluster.async_client_, send_(_, _, _))
      .WillOnce(Invoke([&](Envoy::Http::RequestMessagePtr&, Envoy::Http::AsyncClient::Callbacks& cb,
                           const Envoy::Http::AsyncClient::RequestOptions&) {
        captured_cb = &cb;
        return &request;
      }));

  // Because init_manager is already Initialized, on_init runs immediately during creation.
  auto injector = newFrom("credential_injector_async_test", "grpc_callout", "",
                          "http.test.credential_injector.", "metatron");
  ASSERT_THAT(injector.status(), IsOk());
  ASSERT_NE(nullptr, captured_cb);

  Envoy::Http::ResponseHeaderMapPtr resp_headers(new Envoy::Http::TestResponseHeaderMapImpl(
      {{":status", "200"}, {"content-type", "application/grpc"}}));
  Envoy::Http::ResponseMessagePtr response(
      new Envoy::Http::ResponseMessageImpl(std::move(resp_headers)));
  const std::string grpc_payload = std::string({0, 0, 0, 0, 15}) + "Bearer grpc-tok";
  response->body().add(grpc_payload);
  Envoy::Http::ResponseTrailerMapPtr resp_trailers(
      new Envoy::Http::TestResponseTrailerMapImpl({{"grpc-status", "0"}}));
  response->trailers(std::move(resp_trailers));
  captured_cb->onSuccess(request, std::move(response));

  Envoy::Http::TestRequestHeaderMapImpl req_headers{{":method", "GET"}};
  EXPECT_THAT(injector.value()->inject(req_headers, /*overwrite=*/false), IsOk());
  EXPECT_EQ("Bearer grpc-tok", req_headers.get_("authorization"));
  EXPECT_EQ(
      1UL,
      context_.store_.counter("http.test.credential_injector.metatron.fetch_succeeded").value());
}

TEST_F(DynamicModuleCredentialInjectorTest, HttpCalloutFailurePostsToMainDispatcher) {
  EXPECT_CALL(init_manager_, state()).WillRepeatedly(Return(Init::Manager::State::Initialized));

  NiceMock<Upstream::MockThreadLocalCluster> tl_cluster;
  EXPECT_CALL(context_.cluster_manager_, getThreadLocalCluster("token_cluster"))
      .WillOnce(Return(&tl_cluster));
  Envoy::Http::MockAsyncClientRequest request(&tl_cluster.async_client_);
  Envoy::Http::AsyncClient::Callbacks* captured_cb = nullptr;
  EXPECT_CALL(tl_cluster.async_client_, send_(_, _, _))
      .WillOnce(Invoke([&](Envoy::Http::RequestMessagePtr&, Envoy::Http::AsyncClient::Callbacks& cb,
                           const Envoy::Http::AsyncClient::RequestOptions&) {
        captured_cb = &cb;
        return &request;
      }));
  EXPECT_CALL(context_.dispatcher_, post(_)).WillOnce(Invoke([](Event::PostCb cb) { cb(); }));

  auto injector = newFrom("credential_injector_async_test", "async_http_callout");
  ASSERT_THAT(injector.status(), IsOk());
  ASSERT_NE(nullptr, captured_cb);

  captured_cb->onFailure(request, Envoy::Http::AsyncClient::FailureReason::Reset);
  EXPECT_EQ(1UL, context_.store_.counter("http.test.credential_injector.fetch_failed").value());
}

TEST_F(DynamicModuleCredentialInjectorTest, PendingCalloutCancelledOnDestroy) {
  EXPECT_CALL(init_manager_, state()).WillRepeatedly(Return(Init::Manager::State::Initialized));

  NiceMock<Upstream::MockThreadLocalCluster> tl_cluster;
  EXPECT_CALL(context_.cluster_manager_, getThreadLocalCluster("token_cluster"))
      .WillOnce(Return(&tl_cluster));
  Envoy::Http::MockAsyncClientRequest request(&tl_cluster.async_client_);
  EXPECT_CALL(tl_cluster.async_client_, send_(_, _, _)).WillOnce(Return(&request));
  EXPECT_CALL(request, cancel());

  auto injector = newFrom("credential_injector_async_test", "async_http_callout");
  ASSERT_THAT(injector.status(), IsOk());
  injector.value().reset();
}

} // namespace
} // namespace DynamicModules
} // namespace InjectedCredentials
} // namespace Http
} // namespace Extensions
} // namespace Envoy
