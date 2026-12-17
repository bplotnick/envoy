#include <thread>
#include <vector>

#include "source/extensions/http/injected_credentials/dynamic_modules/credential_injector.h"

#include "test/extensions/dynamic_modules/util.h"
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

Extensions::DynamicModules::DynamicModulePtr loadModule(const std::string& name) {
  auto module = Extensions::DynamicModules::newDynamicModule(
      Extensions::DynamicModules::testSharedObjectPath(name, "c"), /*do_not_close=*/true);
  EXPECT_THAT(module.status(), IsOk());
  return std::move(module.value());
}

absl::StatusOr<DynamicModuleCredentialInjectorSharedPtr>
newFrom(const std::string& module_name, absl::string_view injector_name = "inject",
        absl::string_view config = "") {
  return newDynamicModuleCredentialInjector(injector_name, config, loadModule(module_name));
}

TEST(DynamicModuleCredentialInjectorTest, MissingSymbolIsNotFound) {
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

TEST(DynamicModuleCredentialInjectorTest, ConfigNewNullIsInvalidArgument) {
  auto result = newFrom("credential_injector_config_new_fail");
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(absl::IsInvalidArgument(result.status()));
}

TEST(DynamicModuleCredentialInjectorTest, InjectSucceeds) {
  auto injector = newFrom("credential_injector_test", "inject", "Bearer secret-123");
  ASSERT_THAT(injector.status(), IsOk());

  Envoy::Http::TestRequestHeaderMapImpl headers{{":method", "GET"}};
  EXPECT_THAT(injector.value()->inject(headers, /*overwrite=*/false), IsOk());
  EXPECT_EQ("Bearer secret-123", headers.get_("authorization"));
}

TEST(DynamicModuleCredentialInjectorTest, InjectAlreadyExistsWhenOverwriteFalse) {
  auto injector = newFrom("credential_injector_test", "inject", "Bearer new-token");
  ASSERT_THAT(injector.status(), IsOk());

  Envoy::Http::TestRequestHeaderMapImpl headers{{":method", "GET"},
                                                {"authorization", "Bearer existing"}};
  const absl::Status status = injector.value()->inject(headers, /*overwrite=*/false);
  EXPECT_TRUE(absl::IsAlreadyExists(status));
  EXPECT_EQ("Bearer existing", headers.get_("authorization"));
}

TEST(DynamicModuleCredentialInjectorTest, InjectOverwritesWhenOverwriteTrue) {
  auto injector = newFrom("credential_injector_test", "inject", "Bearer new-token");
  ASSERT_THAT(injector.status(), IsOk());

  Envoy::Http::TestRequestHeaderMapImpl headers{{":method", "GET"},
                                                {"authorization", "Bearer existing"}};
  EXPECT_THAT(injector.value()->inject(headers, /*overwrite=*/true), IsOk());
  EXPECT_EQ("Bearer new-token", headers.get_("authorization"));
}

TEST(DynamicModuleCredentialInjectorTest, AlreadyExistsWhenOverwriteTrueTreatedAsFailure) {
  auto injector = newFrom("credential_injector_test", "always_already_exists");
  ASSERT_THAT(injector.status(), IsOk());

  Envoy::Http::TestRequestHeaderMapImpl headers{{":method", "GET"}};
  const absl::Status status = injector.value()->inject(headers, /*overwrite=*/true);
  EXPECT_TRUE(absl::IsInternal(status));
  EXPECT_THAT(std::string(status.message()), testing::HasSubstr("overwrite is true"));
}

TEST(DynamicModuleCredentialInjectorTest, FailWithErrorDetails) {
  auto injector = newFrom("credential_injector_test", "fail_with_error", "vault token expired");
  ASSERT_THAT(injector.status(), IsOk());

  Envoy::Http::TestRequestHeaderMapImpl headers{{":method", "GET"}};
  const absl::Status status = injector.value()->inject(headers, /*overwrite=*/false);
  EXPECT_TRUE(absl::IsInternal(status));
  EXPECT_EQ("vault token expired", status.message());
}

TEST(DynamicModuleCredentialInjectorTest, FailWithoutErrorDetails) {
  auto injector = newFrom("credential_injector_test", "fail_no_error");
  ASSERT_THAT(injector.status(), IsOk());

  Envoy::Http::TestRequestHeaderMapImpl headers{{":method", "GET"}};
  const absl::Status status = injector.value()->inject(headers, /*overwrite=*/false);
  EXPECT_TRUE(absl::IsInternal(status));
  EXPECT_EQ("Failed to inject credential", status.message());
}

TEST(DynamicModuleCredentialInjectorTest, UnknownResultTreatedAsFailure) {
  auto injector = newFrom("credential_injector_test", "unknown_result");
  ASSERT_THAT(injector.status(), IsOk());

  Envoy::Http::TestRequestHeaderMapImpl headers{{":method", "GET"}};
  const absl::Status status = injector.value()->inject(headers, /*overwrite=*/false);
  EXPECT_TRUE(absl::IsInternal(status));
  EXPECT_THAT(std::string(status.message()), testing::HasSubstr("unknown result"));
}

TEST(DynamicModuleCredentialInjectorTest, HeaderOps) {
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

TEST(DynamicModuleCredentialInjectorTest, InjectIsConcurrent) {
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

} // namespace
} // namespace DynamicModules
} // namespace InjectedCredentials
} // namespace Http
} // namespace Extensions
} // namespace Envoy
