#include <chrono>
#include <optional>
#include <vector>

#include "source/common/http/message_impl.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/http/injected_credentials/dynamic_modules/credential_injector.h"

#include "test/mocks/filesystem/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/init/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/upstream/thread_local_cluster.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Http {
namespace InjectedCredentials {
namespace DynamicModules {
namespace {

envoy_dynamic_module_type_module_buffer strBuf(absl::string_view s) { return {s.data(), s.size()}; }

// Exercises the extern "C" callbacks directly against a stack-allocated context, without loading a
// module.
class CredentialInjectorAbiImplTest : public testing::Test {
public:
  CredentialInjectorAbiImplTest() : context_{headers_, std::nullopt} {}

  envoy_dynamic_module_type_credential_injector_context_envoy_ptr ptr() {
    return static_cast<void*>(&context_);
  }

  Envoy::Http::TestRequestHeaderMapImpl headers_{
      {":method", "GET"}, {"x-single", "a"}, {"x-multi", "v1"}, {"x-multi", "v2"}};
  CredentialInjectorContext context_;
};

TEST_F(CredentialInjectorAbiImplTest, GetHeadersSize) {
  EXPECT_EQ(headers_.size(),
            envoy_dynamic_module_callback_credential_injector_get_headers_size(ptr()));
}

TEST_F(CredentialInjectorAbiImplTest, GetHeadersPopulatesArray) {
  const size_t count = envoy_dynamic_module_callback_credential_injector_get_headers_size(ptr());
  std::vector<envoy_dynamic_module_type_envoy_http_header> result(count);
  ASSERT_TRUE(envoy_dynamic_module_callback_credential_injector_get_headers(ptr(), result.data()));
  bool found_single = false;
  for (const auto& header : result) {
    if (absl::string_view(header.key_ptr, header.key_length) == "x-single") {
      EXPECT_EQ("a", absl::string_view(header.value_ptr, header.value_length));
      found_single = true;
    }
  }
  EXPECT_TRUE(found_single);
}

TEST_F(CredentialInjectorAbiImplTest, GetHeaderValueSingle) {
  envoy_dynamic_module_type_envoy_buffer value{nullptr, 0};
  size_t total = 0;
  ASSERT_TRUE(envoy_dynamic_module_callback_credential_injector_get_header_value(
      ptr(), strBuf("x-single"), &value, 0, &total));
  EXPECT_EQ("a", absl::string_view(value.ptr, value.length));
  EXPECT_EQ(1, total);
}

TEST_F(CredentialInjectorAbiImplTest, GetHeaderValueMultiValueByIndex) {
  envoy_dynamic_module_type_envoy_buffer value{nullptr, 0};
  size_t total = 0;
  ASSERT_TRUE(envoy_dynamic_module_callback_credential_injector_get_header_value(
      ptr(), strBuf("x-multi"), &value, 1, &total));
  EXPECT_EQ("v2", absl::string_view(value.ptr, value.length));
  EXPECT_EQ(2, total);
}

TEST_F(CredentialInjectorAbiImplTest, GetHeaderValueMissingKey) {
  envoy_dynamic_module_type_envoy_buffer value{reinterpret_cast<const char*>(1), 1};
  size_t total = 1;
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_get_header_value(
      ptr(), strBuf("x-absent"), &value, 0, &total));
  EXPECT_EQ(nullptr, value.ptr);
  EXPECT_EQ(0, value.length);
  EXPECT_EQ(0, total);
}

TEST_F(CredentialInjectorAbiImplTest, GetHeaderValueIndexOutOfRange) {
  envoy_dynamic_module_type_envoy_buffer value{nullptr, 0};
  size_t total = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_get_header_value(
      ptr(), strBuf("x-multi"), &value, 5, &total));
  EXPECT_EQ(2, total);
}

TEST_F(CredentialInjectorAbiImplTest, GetHeaderValueNullTotalCountOut) {
  envoy_dynamic_module_type_envoy_buffer value{nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_credential_injector_get_header_value(
      ptr(), strBuf("x-single"), &value, 0, nullptr));
}

TEST_F(CredentialInjectorAbiImplTest, SetHeaderCreates) {
  EXPECT_TRUE(envoy_dynamic_module_callback_credential_injector_set_header(ptr(), strBuf("x-new"),
                                                                           strBuf("value")));
  EXPECT_EQ("value", headers_.get_("x-new"));
}

TEST_F(CredentialInjectorAbiImplTest, SetHeaderReplacesAllValues) {
  EXPECT_TRUE(envoy_dynamic_module_callback_credential_injector_set_header(ptr(), strBuf("x-multi"),
                                                                           strBuf("only")));
  EXPECT_EQ(1, headers_.get(Envoy::Http::LowerCaseString("x-multi")).size());
  EXPECT_EQ("only", headers_.get_("x-multi"));
}

TEST_F(CredentialInjectorAbiImplTest, SetHeaderWithEmptyValueSetsEmpty) {
  EXPECT_TRUE(envoy_dynamic_module_callback_credential_injector_set_header(
      ptr(), strBuf("x-single"), {nullptr, 0}));
  EXPECT_EQ(1, headers_.get(Envoy::Http::LowerCaseString("x-single")).size());
  EXPECT_EQ("", headers_.get_("x-single"));
}

TEST_F(CredentialInjectorAbiImplTest, SetHeaderUppercaseKeyIsLowercased) {
  EXPECT_TRUE(envoy_dynamic_module_callback_credential_injector_set_header(
      ptr(), strBuf("Authorization"), strBuf("Bearer tok")));
  EXPECT_EQ("Bearer tok", headers_.get_("authorization"));
}

TEST_F(CredentialInjectorAbiImplTest, SetHeaderInvalidBuffersAndHeadersRejected) {
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_set_header(ptr(), {nullptr, 0},
                                                                            strBuf("v")));
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_set_header(ptr(), {nullptr, 4},
                                                                            strBuf("v")));
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_set_header(ptr(), strBuf("x-key"),
                                                                            {nullptr, 4}));
  // Invalid header names (spaces, CR/LF, bare colon).
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_set_header(
      ptr(), strBuf("bad key"), strBuf("v")));
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_set_header(
      ptr(), strBuf("bad\r\nkey"), strBuf("v")));
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_set_header(ptr(), strBuf(":"),
                                                                            strBuf("v")));
  // Invalid header values (trailing newline, CR, embedded NUL).
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_set_header(
      ptr(), strBuf("authorization"), strBuf("Bearer tok\n")));
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_set_header(
      ptr(), strBuf("authorization"), strBuf("Bearer tok\r")));
  const std::string nul_value("Bearer \0tok", 11);
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_set_header(
      ptr(), strBuf("authorization"), strBuf(nul_value)));
  EXPECT_TRUE(headers_.get(Envoy::Http::LowerCaseString("authorization")).empty());
}

TEST_F(CredentialInjectorAbiImplTest, AddHeaderPreservesExisting) {
  EXPECT_TRUE(envoy_dynamic_module_callback_credential_injector_add_header(
      ptr(), strBuf("x-single"), strBuf("b")));
  EXPECT_EQ(2, headers_.get(Envoy::Http::LowerCaseString("x-single")).size());
}

TEST_F(CredentialInjectorAbiImplTest, AddHeaderCreatesWhenAbsent) {
  EXPECT_TRUE(envoy_dynamic_module_callback_credential_injector_add_header(ptr(), strBuf("x-fresh"),
                                                                           strBuf("v")));
  EXPECT_EQ("v", headers_.get_("x-fresh"));
}

TEST_F(CredentialInjectorAbiImplTest, AddHeaderInvalidBuffersAndHeadersRejected) {
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_add_header(ptr(), {nullptr, 0},
                                                                            strBuf("v")));
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_add_header(ptr(), {nullptr, 4},
                                                                            strBuf("v")));
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_add_header(ptr(), strBuf("x-key"),
                                                                            {nullptr, 4}));
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_add_header(
      ptr(), strBuf("bad key"), strBuf("v")));
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_add_header(ptr(), strBuf("x-key"),
                                                                            strBuf("bad\nvalue")));
}

TEST_F(CredentialInjectorAbiImplTest, RemoveHeaderExistingAndMissing) {
  EXPECT_TRUE(
      envoy_dynamic_module_callback_credential_injector_remove_header(ptr(), strBuf("x-multi")));
  EXPECT_TRUE(headers_.get(Envoy::Http::LowerCaseString("x-multi")).empty());
  // Removing a non-existent header also succeeds.
  EXPECT_TRUE(
      envoy_dynamic_module_callback_credential_injector_remove_header(ptr(), strBuf("x-absent")));
}

TEST_F(CredentialInjectorAbiImplTest, RemoveHeaderInvalidBuffersAndHeadersRejected) {
  EXPECT_FALSE(
      envoy_dynamic_module_callback_credential_injector_remove_header(ptr(), {nullptr, 0}));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_credential_injector_remove_header(ptr(), {nullptr, 4}));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_credential_injector_remove_header(ptr(), strBuf("bad key")));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_credential_injector_remove_header(ptr(), strBuf("bad\r\n")));
}

TEST_F(CredentialInjectorAbiImplTest, SetErrorDetails) {
  EXPECT_FALSE(context_.error_details.has_value());

  envoy_dynamic_module_callback_credential_injector_set_error_details(ptr(), strBuf("first error"));
  ASSERT_TRUE(context_.error_details.has_value());
  EXPECT_EQ("first error", *context_.error_details);

  // Subsequent call overwrites the previous message.
  envoy_dynamic_module_callback_credential_injector_set_error_details(ptr(),
                                                                      strBuf("second error"));
  EXPECT_EQ("second error", *context_.error_details);

  // Invalid null pointer with non-zero length is ignored.
  envoy_dynamic_module_callback_credential_injector_set_error_details(ptr(), {nullptr, 5});
  EXPECT_EQ("second error", *context_.error_details);

  // Empty buffer sets empty string.
  envoy_dynamic_module_callback_credential_injector_set_error_details(ptr(), {nullptr, 0});
  EXPECT_EQ("", *context_.error_details);
}

// Exercises the config-level extern "C" callbacks directly against a
// DynamicModuleCredentialInjector without loading a shared library.
class CredentialInjectorConfigAbiImplTest : public testing::Test {
public:
  CredentialInjectorConfigAbiImplTest()
      : config_(std::make_shared<DynamicModuleCredentialInjector>(
            "test_injector", "", nullptr, "http.test.credential_injector.", context_)) {}

  envoy_dynamic_module_type_credential_injector_config_envoy_ptr configPtr() {
    return config_->thisAsVoidPtr();
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  DynamicModuleCredentialInjectorSharedPtr config_;
};

TEST_F(CredentialInjectorConfigAbiImplTest, DefineAndIncrementCounter) {
  size_t id = 0;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_credential_injector_config_define_counter(
                configPtr(), strBuf("decrypt_succeeded"), nullptr, 0, &id));
  EXPECT_NE(0, id);

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_credential_injector_config_increment_counter(
                configPtr(), id, nullptr, 0, 3));
  EXPECT_EQ(3UL,
            context_.store_.counter("http.test.credential_injector.decrypt_succeeded").value());

  // Unknown counter id returns MetricNotFound.
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_credential_injector_config_increment_counter(
                configPtr(), 9999, nullptr, 0, 1));

  // Once frozen, define_counter returns Frozen.
  config_->stat_creation_frozen_.store(true);
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_credential_injector_config_define_counter(
                configPtr(), strBuf("late_counter"), nullptr, 0, &id));
}

TEST_F(CredentialInjectorConfigAbiImplTest, DefineAndIncrementCounterVec) {
  envoy_dynamic_module_type_module_buffer labels[1] = {strBuf("status")};
  size_t vec_id = 0;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_credential_injector_config_define_counter(
                configPtr(), strBuf("decrypt_total"), labels, 1, &vec_id));

  envoy_dynamic_module_type_module_buffer vals[1] = {strBuf("ok")};
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_credential_injector_config_increment_counter(
                configPtr(), vec_id, vals, 1, 2));

  // Wrong label count returns InvalidLabels.
  envoy_dynamic_module_type_module_buffer two_vals[2] = {strBuf("ok"), strBuf("extra")};
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_InvalidLabels,
            envoy_dynamic_module_callback_credential_injector_config_increment_counter(
                configPtr(), vec_id, two_vals, 2, 1));

  // Null label values with non-zero length returns InvalidLabels.
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_InvalidLabels,
            envoy_dynamic_module_callback_credential_injector_config_increment_counter(
                configPtr(), vec_id, nullptr, 1, 1));

  // Unknown vec id returns MetricNotFound.
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_credential_injector_config_increment_counter(
                configPtr(), 9999, vals, 1, 1));
}

TEST_F(CredentialInjectorConfigAbiImplTest, TimerLifecycle) {
  bool fired = false;
  static bool* fired_ptr = nullptr;
  fired_ptr = &fired;
  config_->in_module_config_ = reinterpret_cast<const void*>(1);
  config_->on_timer_fired_ = [](envoy_dynamic_module_type_credential_injector_config_envoy_ptr,
                                envoy_dynamic_module_type_credential_injector_config_module_ptr,
                                envoy_dynamic_module_type_credential_injector_timer_module_ptr) {
    *fired_ptr = true;
  };

  auto* mock_timer = new NiceMock<Event::MockTimer>(&context_.dispatcher_);
  auto* timer_ptr = envoy_dynamic_module_callback_credential_injector_config_timer_new(configPtr());
  ASSERT_NE(nullptr, timer_ptr);

  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_timer_enabled(timer_ptr));
  envoy_dynamic_module_callback_credential_injector_timer_enable(timer_ptr, 100);
  EXPECT_TRUE(envoy_dynamic_module_callback_credential_injector_timer_enabled(timer_ptr));

  mock_timer->invokeCallback();
  EXPECT_TRUE(fired);

  envoy_dynamic_module_callback_credential_injector_timer_disable(timer_ptr);
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_timer_enabled(timer_ptr));

  // Null timer pointers are handled safely.
  envoy_dynamic_module_callback_credential_injector_timer_enable(nullptr, 10);
  envoy_dynamic_module_callback_credential_injector_timer_disable(nullptr);
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_timer_enabled(nullptr));

  envoy_dynamic_module_callback_credential_injector_timer_delete(timer_ptr);
  config_->in_module_config_ = nullptr;
}

TEST_F(CredentialInjectorConfigAbiImplTest, FileWatcherAddWatch) {
  // Fails when on_file_changed_ is not registered.
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_config_file_watcher_add_watch(
      configPtr(), strBuf("/tmp/secret"), envoy_dynamic_module_type_file_watcher_event_Modified));

  std::string observed_path;
  uint32_t observed_events = 0;
  static std::string* observed_path_ptr = nullptr;
  static uint32_t* observed_events_ptr = nullptr;
  observed_path_ptr = &observed_path;
  observed_events_ptr = &observed_events;

  config_->in_module_config_ = reinterpret_cast<const void*>(1);
  config_->on_file_changed_ = [](envoy_dynamic_module_type_credential_injector_config_envoy_ptr,
                                 envoy_dynamic_module_type_credential_injector_config_module_ptr,
                                 envoy_dynamic_module_type_envoy_buffer path, uint32_t events) {
    *observed_path_ptr = std::string(path.ptr, path.length);
    *observed_events_ptr = events;
  };

  // Invalid null buffer with non-zero length is rejected.
  EXPECT_FALSE(envoy_dynamic_module_callback_credential_injector_config_file_watcher_add_watch(
      configPtr(), {nullptr, 5}, envoy_dynamic_module_type_file_watcher_event_Modified));

  auto* mock_watcher = new NiceMock<Filesystem::MockWatcher>();
  Filesystem::Watcher::OnChangedCb captured_cb;
  EXPECT_CALL(context_.dispatcher_, createFilesystemWatcher_())
      .WillOnce(testing::Return(mock_watcher));
  EXPECT_CALL(*mock_watcher, addWatch("/tmp/secret.mte", _, _))
      .WillOnce(testing::Invoke(
          [&](absl::string_view, uint32_t, Filesystem::Watcher::OnChangedCb cb) -> absl::Status {
            captured_cb = std::move(cb);
            return absl::OkStatus();
          }));
  // A second watch reuses the same underlying Filesystem::Watcher (createFilesystemWatcher_ is
  // only called once).
  EXPECT_CALL(*mock_watcher, addWatch("/tmp/secret.mtp", _, _))
      .WillOnce(testing::Return(absl::OkStatus()));

  EXPECT_TRUE(envoy_dynamic_module_callback_credential_injector_config_file_watcher_add_watch(
      configPtr(), strBuf("/tmp/secret.mte"),
      envoy_dynamic_module_type_file_watcher_event_Modified));
  EXPECT_TRUE(envoy_dynamic_module_callback_credential_injector_config_file_watcher_add_watch(
      configPtr(), strBuf("/tmp/secret.mtp"),
      envoy_dynamic_module_type_file_watcher_event_MovedTo));
  ASSERT_TRUE(captured_cb != nullptr);
  EXPECT_TRUE(captured_cb(envoy_dynamic_module_type_file_watcher_event_Modified).ok());
  EXPECT_EQ("/tmp/secret.mte", observed_path);
  EXPECT_EQ(envoy_dynamic_module_type_file_watcher_event_Modified, observed_events);
  config_->in_module_config_ = nullptr;
}

TEST_F(CredentialInjectorConfigAbiImplTest, HttpCalloutValidationAndErrors) {
  uint64_t callout_id = 0;

  // Missing required headers.
  envoy_dynamic_module_type_module_http_header incomplete[1] = {{"x-foo", 5, "bar", 3}};
  EXPECT_EQ(
      envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders,
      envoy_dynamic_module_callback_credential_injector_config_http_callout(
          configPtr(), &callout_id, strBuf("token_cluster"), incomplete, 1, {nullptr, 0}, 1000));

  // Invalid header value (newline).
  envoy_dynamic_module_type_module_http_header bad_hdr[3] = {
      {":method", 7, "GET", 3},
      {":path", 5, "/tok\n", 5},
      {":authority", 10, "host", 4},
  };
  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest,
            envoy_dynamic_module_callback_credential_injector_config_http_callout(
                configPtr(), &callout_id, strBuf("token_cluster"), bad_hdr, 3, {nullptr, 0}, 1000));

  // Valid headers, but on_http_callout_done_ is null.
  envoy_dynamic_module_type_module_http_header valid_hdr[3] = {
      {":method", 7, "GET", 3},
      {":path", 5, "/tok", 4},
      {":authority", 10, "host", 4},
  };
  EXPECT_EQ(
      envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest,
      envoy_dynamic_module_callback_credential_injector_config_http_callout(
          configPtr(), &callout_id, strBuf("token_cluster"), valid_hdr, 3, {nullptr, 0}, 1000));

  // With hook registered, missing cluster returns ClusterNotFound.
  config_->on_http_callout_done_ =
      [](envoy_dynamic_module_type_credential_injector_config_envoy_ptr,
         envoy_dynamic_module_type_credential_injector_config_module_ptr, uint64_t,
         envoy_dynamic_module_type_http_callout_result,
         envoy_dynamic_module_type_envoy_http_header*, size_t,
         envoy_dynamic_module_type_envoy_buffer*, size_t,
         envoy_dynamic_module_type_envoy_http_header*, size_t) {};
  EXPECT_CALL(context_.cluster_manager_, getThreadLocalCluster("missing_cluster"))
      .WillOnce(testing::Return(nullptr));
  EXPECT_EQ(
      envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound,
      envoy_dynamic_module_callback_credential_injector_config_http_callout(
          configPtr(), &callout_id, strBuf("missing_cluster"), valid_hdr, 3, {nullptr, 0}, 1000));

  // Signal init complete is a safe no-op when no init target was registered.
  envoy_dynamic_module_callback_credential_injector_config_signal_init_complete(configPtr());
}

} // namespace
} // namespace DynamicModules
} // namespace InjectedCredentials
} // namespace Http
} // namespace Extensions
} // namespace Envoy
