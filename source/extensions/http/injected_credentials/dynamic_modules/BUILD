load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_extension",
    "envoy_cc_library",
    "envoy_extension_package",
)

licenses(["notice"])  # Apache 2

envoy_extension_package()

envoy_cc_library(
    name = "credential_injector_lib",
    srcs = [
        "abi_impl.cc",
        "credential_injector.cc",
    ],
    hdrs = ["credential_injector.h"],
    deps = [
        "//envoy/event:dispatcher_interface",
        "//envoy/filesystem:watcher_interface",
        "//envoy/http:async_client_interface",
        "//envoy/http:header_map_interface",
        "//envoy/init:manager_interface",
        "//envoy/server:factory_context_interface",
        "//envoy/stats:stats_interface",
        "//envoy/upstream:cluster_manager_interface",
        "//source/common/common:assert_lib",
        "//source/common/common:minimal_logger_lib",
        "//source/common/common:statusor_lib",
        "//source/common/common:thread_lib",
        "//source/common/http:header_utility_lib",
        "//source/common/http:message_lib",
        "//source/common/init:target_lib",
        "//source/common/stats:symbol_table_lib",
        "//source/common/stats:utility_lib",
        "//source/extensions/dynamic_modules:abi_context_accessors_lib",
        "//source/extensions/dynamic_modules:abi_impl",
        "//source/extensions/dynamic_modules:dynamic_modules_lib",
        "//source/extensions/dynamic_modules:metric_registry",
        "//source/extensions/http/injected_credentials/common:credential_interface",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:inlined_vector",
        "@abseil-cpp//absl/strings",
    ],
)

envoy_cc_extension(
    name = "config",
    srcs = ["config.cc"],
    hdrs = ["config.h"],
    deps = [
        ":credential_injector_lib",
        "//envoy/common:exception_lib",
        "//envoy/registry",
        "//envoy/server:factory_context_interface",
        "//source/common/protobuf:utility_lib",
        "//source/extensions/dynamic_modules:dynamic_modules_lib",
        "//source/extensions/http/injected_credentials/common:credential_factory_base_lib",
        "@abseil-cpp//absl/strings",
        "@envoy_api//envoy/extensions/http/injected_credentials/dynamic_modules/v3:pkg_cc_proto",
    ],
)
