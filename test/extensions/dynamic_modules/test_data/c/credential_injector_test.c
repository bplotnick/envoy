#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "source/extensions/dynamic_modules/abi/abi.h"

typedef enum {
  MODE_INJECT = 0,
  MODE_HEADER_OPS = 1,
  MODE_ALWAYS_ALREADY_EXISTS = 2,
  MODE_FAIL_WITH_ERROR = 3,
  MODE_FAIL_NO_ERROR = 4,
  MODE_UNKNOWN_RESULT = 5,
} injector_mode_t;

typedef struct {
  injector_mode_t mode;
  char* config;
  size_t config_len;
} injector_config_t;

static envoy_dynamic_module_type_module_buffer str_buf(const char* s) {
  envoy_dynamic_module_type_module_buffer buf;
  buf.ptr = s;
  buf.length = strlen(s);
  return buf;
}

static bool buf_equals(envoy_dynamic_module_type_envoy_buffer buf, const char* literal) {
  size_t len = strlen(literal);
  return buf.length == len && (len == 0 || memcmp(buf.ptr, literal, len) == 0);
}

envoy_dynamic_module_type_abi_version_module_ptr envoy_dynamic_module_on_program_init(void) {
  return envoy_dynamic_modules_abi_version;
}

envoy_dynamic_module_type_credential_injector_config_module_ptr
envoy_dynamic_module_on_credential_injector_config_new(
    envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer name, envoy_dynamic_module_type_envoy_buffer config) {
  injector_mode_t mode;
  if (name.length == 0 || buf_equals(name, "inject")) {
    mode = MODE_INJECT;
  } else if (buf_equals(name, "header_ops")) {
    mode = MODE_HEADER_OPS;
  } else if (buf_equals(name, "always_already_exists")) {
    mode = MODE_ALWAYS_ALREADY_EXISTS;
  } else if (buf_equals(name, "fail_with_error")) {
    mode = MODE_FAIL_WITH_ERROR;
  } else if (buf_equals(name, "fail_no_error")) {
    mode = MODE_FAIL_NO_ERROR;
  } else if (buf_equals(name, "unknown_result")) {
    mode = MODE_UNKNOWN_RESULT;
  } else {
    return NULL;
  }

  injector_config_t* cfg = (injector_config_t*)malloc(sizeof(injector_config_t));
  if (cfg == NULL) {
    return NULL;
  }
  cfg->mode = mode;
  cfg->config_len = config.length;
  if (config.length > 0 && config.ptr != NULL) {
    cfg->config = (char*)malloc(config.length);
    if (cfg->config == NULL) {
      free(cfg);
      return NULL;
    }
    memcpy(cfg->config, config.ptr, config.length);
  } else {
    cfg->config = NULL;
  }
  return cfg;
}

void envoy_dynamic_module_on_credential_injector_config_destroy(
    envoy_dynamic_module_type_credential_injector_config_module_ptr config_module_ptr) {
  injector_config_t* cfg = (injector_config_t*)config_module_ptr;
  if (cfg != NULL) {
    free(cfg->config);
    free(cfg);
  }
}

envoy_dynamic_module_type_credential_injector_result
envoy_dynamic_module_on_credential_injector_inject(
    envoy_dynamic_module_type_credential_injector_config_module_ptr config_module_ptr,
    envoy_dynamic_module_type_credential_injector_context_envoy_ptr envoy_ptr, bool overwrite) {
  const injector_config_t* cfg = (const injector_config_t*)config_module_ptr;

  switch (cfg->mode) {
  case MODE_INJECT: {
    envoy_dynamic_module_type_envoy_buffer existing;
    size_t total_count = 0;
    if (!overwrite && envoy_dynamic_module_callback_credential_injector_get_header_value(
                          envoy_ptr, str_buf("authorization"), &existing, 0, &total_count)) {
      return envoy_dynamic_module_type_credential_injector_result_AlreadyExists;
    }
    envoy_dynamic_module_type_module_buffer token;
    if (cfg->config != NULL && cfg->config_len > 0) {
      token.ptr = cfg->config;
      token.length = cfg->config_len;
    } else {
      token = str_buf("Bearer default-token");
    }
    envoy_dynamic_module_callback_credential_injector_set_header(envoy_ptr,
                                                                 str_buf("authorization"), token);
    return envoy_dynamic_module_type_credential_injector_result_Injected;
  }
  case MODE_HEADER_OPS: {
    envoy_dynamic_module_type_envoy_buffer value;
    size_t total_count = 0;
    if (envoy_dynamic_module_callback_credential_injector_get_header_value(
            envoy_ptr, str_buf("x-test-input"), &value, 0, &total_count)) {
      envoy_dynamic_module_type_module_buffer echoed;
      echoed.ptr = value.ptr;
      echoed.length = value.length;
      envoy_dynamic_module_callback_credential_injector_set_header(
          envoy_ptr, str_buf("x-dynamic-module-echo"), echoed);
    }
    envoy_dynamic_module_callback_credential_injector_add_header(
        envoy_ptr, str_buf("x-dynamic-module-added"), str_buf("one"));
    envoy_dynamic_module_callback_credential_injector_add_header(
        envoy_ptr, str_buf("x-dynamic-module-added"), str_buf("two"));
    envoy_dynamic_module_callback_credential_injector_remove_header(envoy_ptr,
                                                                    str_buf("x-remove-me"));
    envoy_dynamic_module_type_module_buffer token =
        (cfg->config != NULL && cfg->config_len > 0)
            ? (envoy_dynamic_module_type_module_buffer){cfg->config, cfg->config_len}
            : str_buf("Bearer header-ops-token");
    envoy_dynamic_module_callback_credential_injector_set_header(envoy_ptr,
                                                                 str_buf("authorization"), token);
    return envoy_dynamic_module_type_credential_injector_result_Injected;
  }
  case MODE_ALWAYS_ALREADY_EXISTS:
    return envoy_dynamic_module_type_credential_injector_result_AlreadyExists;
  case MODE_FAIL_WITH_ERROR: {
    envoy_dynamic_module_type_module_buffer err =
        (cfg->config != NULL && cfg->config_len > 0)
            ? (envoy_dynamic_module_type_module_buffer){cfg->config, cfg->config_len}
            : str_buf("custom injection error");
    envoy_dynamic_module_callback_credential_injector_set_error_details(envoy_ptr, err);
    return envoy_dynamic_module_type_credential_injector_result_Failed;
  }
  case MODE_FAIL_NO_ERROR:
    return envoy_dynamic_module_type_credential_injector_result_Failed;
  case MODE_UNKNOWN_RESULT:
    return (envoy_dynamic_module_type_credential_injector_result)99;
  }
  return envoy_dynamic_module_type_credential_injector_result_Failed;
}
