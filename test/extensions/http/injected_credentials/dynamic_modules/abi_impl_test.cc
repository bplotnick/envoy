#include <optional>
#include <vector>

#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/http/injected_credentials/dynamic_modules/credential_injector.h"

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

} // namespace
} // namespace DynamicModules
} // namespace InjectedCredentials
} // namespace Http
} // namespace Extensions
} // namespace Envoy
