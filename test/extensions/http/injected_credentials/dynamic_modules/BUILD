load(
    "//bazel:envoy_build_system.bzl",
    "envoy_package",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_cc_dyn_module_test",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_extension_cc_dyn_module_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:credential_injector_config_new_fail",
        "//test/extensions/dynamic_modules/test_data/c:credential_injector_missing_config_destroy",
        "//test/extensions/dynamic_modules/test_data/c:credential_injector_missing_config_new",
        "//test/extensions/dynamic_modules/test_data/c:credential_injector_missing_inject",
        "//test/extensions/dynamic_modules/test_data/c:credential_injector_no_op",
        "//test/extensions/dynamic_modules/test_data/c:credential_injector_test",
    ],
    extension_names = ["envoy.http.injected_credentials.dynamic_modules"],
    deps = [
        "//envoy/registry",
        "//source/extensions/http/injected_credentials/dynamic_modules:config",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/init:init_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/http/injected_credentials/dynamic_modules/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_dyn_module_test(
    name = "credential_injector_test",
    srcs = ["credential_injector_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:credential_injector_async_test",
        "//test/extensions/dynamic_modules/test_data/c:credential_injector_config_new_fail",
        "//test/extensions/dynamic_modules/test_data/c:credential_injector_missing_config_destroy",
        "//test/extensions/dynamic_modules/test_data/c:credential_injector_missing_config_new",
        "//test/extensions/dynamic_modules/test_data/c:credential_injector_missing_inject",
        "//test/extensions/dynamic_modules/test_data/c:credential_injector_no_op",
        "//test/extensions/dynamic_modules/test_data/c:credential_injector_test",
    ],
    extension_names = ["envoy.http.injected_credentials.dynamic_modules"],
    deps = [
        "//source/common/http:message_lib",
        "//source/extensions/http/injected_credentials/dynamic_modules:credential_injector_lib",
        "//test/extensions/dynamic_modules:util",
        "//test/mocks/filesystem:filesystem_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/init:init_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/upstream:thread_local_cluster_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
    ],
)

# Calls the extern "C" callbacks directly against a stack-allocated context / config, so no
# module is loaded and the dyn-module link options are not needed.
envoy_extension_cc_test(
    name = "abi_impl_test",
    srcs = ["abi_impl_test.cc"],
    extension_names = ["envoy.http.injected_credentials.dynamic_modules"],
    deps = [
        "//source/common/http:message_lib",
        "//source/extensions/http/injected_credentials/dynamic_modules:credential_injector_lib",
        "//test/mocks/filesystem:filesystem_mocks",
        "//test/mocks/http:http_mocks",
        "//test/mocks/init:init_mocks",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/upstream:thread_local_cluster_mocks",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_dyn_module_test(
    name = "integration_test",
    size = "large",
    srcs = ["integration_test.cc"],
    data = [
        "//test/extensions/dynamic_modules/test_data/c:credential_injector_async_test",
        "//test/extensions/dynamic_modules/test_data/c:credential_injector_test",
        "//test/extensions/dynamic_modules/test_data/rust:credential_injector_integration_test",
    ],
    extension_names = ["envoy.http.injected_credentials.dynamic_modules"],
    deps = [
        "//source/extensions/filters/http/credential_injector:config",
        "//source/extensions/http/injected_credentials/dynamic_modules:config",
        "//test/extensions/dynamic_modules:util",
        "//test/integration:http_integration_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/filters/http/credential_injector/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/router/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/upstream_codec/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/http/injected_credentials/dynamic_modules/v3:pkg_cc_proto",
    ],
)
