#include <stdbool.h>

#include "source/extensions/dynamic_modules/abi/abi.h"

envoy_dynamic_module_type_abi_version_module_ptr envoy_dynamic_module_on_program_init(void) {
  return envoy_dynamic_modules_abi_version;
}

envoy_dynamic_module_type_credential_injector_config_module_ptr
envoy_dynamic_module_on_credential_injector_config_new(
    envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer name, envoy_dynamic_module_type_envoy_buffer config) {
  static int config_dummy = 0;
  return &config_dummy;
}

void envoy_dynamic_module_on_credential_injector_config_destroy(
    envoy_dynamic_module_type_credential_injector_config_module_ptr config_module_ptr) {}

envoy_dynamic_module_type_credential_injector_result
envoy_dynamic_module_on_credential_injector_inject(
    envoy_dynamic_module_type_credential_injector_config_module_ptr config_module_ptr,
    envoy_dynamic_module_type_credential_injector_context_envoy_ptr envoy_ptr, bool overwrite) {
  return envoy_dynamic_module_type_credential_injector_result_Injected;
}
