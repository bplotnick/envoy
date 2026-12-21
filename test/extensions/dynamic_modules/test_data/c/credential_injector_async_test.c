#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "source/extensions/dynamic_modules/abi/abi.h"

typedef enum {
  ASYNC_MODE_HTTP_CALLOUT = 0,
  ASYNC_MODE_GRPC_CALLOUT = 1,
  ASYNC_MODE_TIMER_REFRESH = 2,
  ASYNC_MODE_FILE_WATCH = 3,
} async_mode_t;

typedef struct {
  async_mode_t mode;
  char* config;
  size_t config_len;
  size_t ok_counter_id;
  size_t fail_counter_id;
  size_t extra_counter_id;
  envoy_dynamic_module_type_credential_injector_timer_module_ptr timer;
  int fetch_count;
  pthread_mutex_t mu;
  char* credential;
  size_t credential_len;
} async_config_t;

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

static void set_credential(async_config_t* cfg, const char* data, size_t len) {
  pthread_mutex_lock(&cfg->mu);
  free(cfg->credential);
  cfg->credential = NULL;
  cfg->credential_len = 0;
  if (data != NULL && len > 0) {
    cfg->credential = (char*)malloc(len);
    if (cfg->credential != NULL) {
      memcpy(cfg->credential, data, len);
      cfg->credential_len = len;
    }
  }
  pthread_mutex_unlock(&cfg->mu);
}

static bool read_file_into_credential(async_config_t* cfg, const char* path) {
  FILE* f = fopen(path, "rb");
  if (f == NULL) {
    return false;
  }
  char buf[512];
  size_t n = fread(buf, 1, sizeof(buf), f);
  fclose(f);
  while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
    --n;
  }
  set_credential(cfg, buf, n);
  return n > 0;
}

static void issue_http_callout(
    envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr,
    const char* path) {
  envoy_dynamic_module_type_module_http_header headers[3] = {
      {":method", 7, "GET", 3},
      {":path", 5, path, strlen(path)},
      {":authority", 10, "token.internal", 14},
  };
  uint64_t callout_id = 0;
  envoy_dynamic_module_callback_credential_injector_config_http_callout(
      config_envoy_ptr, &callout_id, str_buf("token_cluster"), headers, 3, (envoy_dynamic_module_type_module_buffer){NULL, 0},
      5000);
}

static void issue_grpc_callout(
    envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr) {
  envoy_dynamic_module_type_module_http_header headers[5] = {
      {":method", 7, "POST", 4},
      {":path", 5, "/DecryptService/Decrypt", 23},
      {":authority", 10, "decrypt.internal", 16},
      {"content-type", 12, "application/grpc", 16},
      {"te", 2, "trailers", 8},
  };
  // 5-byte gRPC frame header (compressed=0, length=4) + "enc1".
  static const char grpc_req[9] = {0, 0, 0, 0, 4, 'e', 'n', 'c', '1'};
  envoy_dynamic_module_type_module_buffer body = {grpc_req, sizeof(grpc_req)};
  uint64_t callout_id = 0;
  envoy_dynamic_module_callback_credential_injector_config_http_callout(
      config_envoy_ptr, &callout_id, str_buf("token_cluster"), headers, 5, body, 5000);
}

envoy_dynamic_module_type_abi_version_module_ptr envoy_dynamic_module_on_program_init(void) {
  return envoy_dynamic_modules_abi_version;
}

envoy_dynamic_module_type_credential_injector_config_module_ptr
envoy_dynamic_module_on_credential_injector_config_new(
    envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer name, envoy_dynamic_module_type_envoy_buffer config) {
  async_mode_t mode;
  if (buf_equals(name, "async_http_callout")) {
    mode = ASYNC_MODE_HTTP_CALLOUT;
  } else if (buf_equals(name, "grpc_callout")) {
    mode = ASYNC_MODE_GRPC_CALLOUT;
  } else if (buf_equals(name, "timer_refresh")) {
    mode = ASYNC_MODE_TIMER_REFRESH;
  } else if (buf_equals(name, "file_watch")) {
    mode = ASYNC_MODE_FILE_WATCH;
  } else {
    return NULL;
  }

  async_config_t* cfg = (async_config_t*)calloc(1, sizeof(async_config_t));
  if (cfg == NULL) {
    return NULL;
  }
  pthread_mutex_init(&cfg->mu, NULL);
  cfg->mode = mode;
  if (config.length > 0 && config.ptr != NULL) {
    cfg->config = (char*)malloc(config.length + 1);
    if (cfg->config == NULL) {
      pthread_mutex_destroy(&cfg->mu);
      free(cfg);
      return NULL;
    }
    memcpy(cfg->config, config.ptr, config.length);
    cfg->config[config.length] = '\0';
    cfg->config_len = config.length;
  }

  envoy_dynamic_module_callback_credential_injector_config_define_counter(
      config_envoy_ptr, str_buf("fetch_succeeded"), NULL, 0, &cfg->ok_counter_id);
  envoy_dynamic_module_callback_credential_injector_config_define_counter(
      config_envoy_ptr, str_buf("fetch_failed"), NULL, 0, &cfg->fail_counter_id);

  if (mode == ASYNC_MODE_TIMER_REFRESH) {
    envoy_dynamic_module_callback_credential_injector_config_define_counter(
        config_envoy_ptr, str_buf("refresh_count"), NULL, 0, &cfg->extra_counter_id);
    cfg->timer = envoy_dynamic_module_callback_credential_injector_config_timer_new(config_envoy_ptr);
  } else if (mode == ASYNC_MODE_FILE_WATCH) {
    envoy_dynamic_module_callback_credential_injector_config_define_counter(
        config_envoy_ptr, str_buf("file_reloaded"), NULL, 0, &cfg->extra_counter_id);
    if (cfg->config != NULL) {
      read_file_into_credential(cfg, cfg->config);
      envoy_dynamic_module_callback_credential_injector_config_file_watcher_add_watch(
          config_envoy_ptr, str_buf(cfg->config),
          envoy_dynamic_module_type_file_watcher_event_MovedTo |
              envoy_dynamic_module_type_file_watcher_event_Modified);
    }
  }

  return cfg;
}

void envoy_dynamic_module_on_credential_injector_config_destroy(
    envoy_dynamic_module_type_credential_injector_config_module_ptr config_module_ptr) {
  async_config_t* cfg = (async_config_t*)config_module_ptr;
  if (cfg == NULL) {
    return;
  }
  if (cfg->timer != NULL) {
    envoy_dynamic_module_callback_credential_injector_timer_delete(cfg->timer);
  }
  pthread_mutex_destroy(&cfg->mu);
  free(cfg->credential);
  free(cfg->config);
  free(cfg);
}

bool envoy_dynamic_module_on_credential_injector_init(
    envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_credential_injector_config_module_ptr config_module_ptr) {
  async_config_t* cfg = (async_config_t*)config_module_ptr;
  switch (cfg->mode) {
  case ASYNC_MODE_HTTP_CALLOUT:
    issue_http_callout(config_envoy_ptr, "/token");
    return false;
  case ASYNC_MODE_GRPC_CALLOUT:
    issue_grpc_callout(config_envoy_ptr);
    return false;
  case ASYNC_MODE_TIMER_REFRESH:
    issue_http_callout(config_envoy_ptr, "/token/v1");
    return false;
  case ASYNC_MODE_FILE_WATCH:
    return true;
  }
  return true;
}

void envoy_dynamic_module_on_credential_injector_http_callout_done(
    envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_credential_injector_config_module_ptr config_module_ptr,
    uint64_t callout_id, envoy_dynamic_module_type_http_callout_result result,
    envoy_dynamic_module_type_envoy_http_header* headers, size_t headers_size,
    envoy_dynamic_module_type_envoy_buffer* body_chunks, size_t body_chunks_size,
    envoy_dynamic_module_type_envoy_http_header* trailers, size_t trailers_size) {
  async_config_t* cfg = (async_config_t*)config_module_ptr;
  (void)callout_id;
  (void)headers;
  (void)headers_size;

  if (result != envoy_dynamic_module_type_http_callout_result_Success) {
    envoy_dynamic_module_callback_credential_injector_config_increment_counter(
        config_envoy_ptr, cfg->fail_counter_id, NULL, 0, 1);
    envoy_dynamic_module_callback_credential_injector_config_signal_init_complete(config_envoy_ptr);
    return;
  }

  // Flatten body chunks.
  size_t total_len = 0;
  for (size_t i = 0; i < body_chunks_size; ++i) {
    total_len += body_chunks[i].length;
  }
  char* body = (char*)malloc(total_len + 1);
  size_t pos = 0;
  for (size_t i = 0; i < body_chunks_size; ++i) {
    if (body_chunks[i].length > 0 && body_chunks[i].ptr != NULL) {
      memcpy(body + pos, body_chunks[i].ptr, body_chunks[i].length);
      pos += body_chunks[i].length;
    }
  }
  body[total_len] = '\0';

  if (cfg->mode == ASYNC_MODE_GRPC_CALLOUT) {
    bool grpc_ok = false;
    for (size_t i = 0; i < trailers_size; ++i) {
      if (trailers[i].key_length == 11 && memcmp(trailers[i].key_ptr, "grpc-status", 11) == 0 &&
          trailers[i].value_length == 1 && trailers[i].value_ptr[0] == '0') {
        grpc_ok = true;
      }
    }
    if (grpc_ok && total_len > 5) {
      set_credential(cfg, body + 5, total_len - 5);
      envoy_dynamic_module_callback_credential_injector_config_increment_counter(
          config_envoy_ptr, cfg->ok_counter_id, NULL, 0, 1);
    } else {
      envoy_dynamic_module_callback_credential_injector_config_increment_counter(
          config_envoy_ptr, cfg->fail_counter_id, NULL, 0, 1);
    }
  } else {
    set_credential(cfg, body, total_len);
    envoy_dynamic_module_callback_credential_injector_config_increment_counter(
        config_envoy_ptr, cfg->ok_counter_id, NULL, 0, 1);
    cfg->fetch_count++;
    if (cfg->mode == ASYNC_MODE_TIMER_REFRESH) {
      if (cfg->fetch_count == 1 && cfg->timer != NULL) {
        envoy_dynamic_module_callback_credential_injector_timer_enable(cfg->timer, 50);
      } else if (cfg->fetch_count >= 2) {
        envoy_dynamic_module_callback_credential_injector_config_increment_counter(
            config_envoy_ptr, cfg->extra_counter_id, NULL, 0, 1);
      }
    }
  }

  free(body);
  envoy_dynamic_module_callback_credential_injector_config_signal_init_complete(config_envoy_ptr);
}

void envoy_dynamic_module_on_credential_injector_timer_fired(
    envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_credential_injector_config_module_ptr config_module_ptr,
    envoy_dynamic_module_type_credential_injector_timer_module_ptr timer_ptr) {
  async_config_t* cfg = (async_config_t*)config_module_ptr;
  if (cfg->mode == ASYNC_MODE_TIMER_REFRESH && timer_ptr == cfg->timer) {
    issue_http_callout(config_envoy_ptr, "/token/v2");
  }
}

void envoy_dynamic_module_on_credential_injector_file_changed(
    envoy_dynamic_module_type_credential_injector_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_credential_injector_config_module_ptr config_module_ptr,
    envoy_dynamic_module_type_envoy_buffer path, uint32_t events) {
  async_config_t* cfg = (async_config_t*)config_module_ptr;
  (void)path;
  (void)events;
  if (cfg->mode == ASYNC_MODE_FILE_WATCH && cfg->config != NULL) {
    if (read_file_into_credential(cfg, cfg->config)) {
      envoy_dynamic_module_callback_credential_injector_config_increment_counter(
          config_envoy_ptr, cfg->extra_counter_id, NULL, 0, 1);
    }
  }
}

envoy_dynamic_module_type_credential_injector_result
envoy_dynamic_module_on_credential_injector_inject(
    envoy_dynamic_module_type_credential_injector_config_module_ptr config_module_ptr,
    envoy_dynamic_module_type_credential_injector_context_envoy_ptr envoy_ptr, bool overwrite) {
  async_config_t* cfg = (async_config_t*)config_module_ptr;
  envoy_dynamic_module_type_envoy_buffer existing;
  if (!overwrite && envoy_dynamic_module_callback_credential_injector_get_header_value(
                        envoy_ptr, str_buf("authorization"), &existing, 0, NULL)) {
    return envoy_dynamic_module_type_credential_injector_result_AlreadyExists;
  }

  pthread_mutex_lock(&cfg->mu);
  if (cfg->credential == NULL || cfg->credential_len == 0) {
    pthread_mutex_unlock(&cfg->mu);
    envoy_dynamic_module_callback_credential_injector_set_error_details(
        envoy_ptr, str_buf("credential not ready"));
    return envoy_dynamic_module_type_credential_injector_result_Failed;
  }
  envoy_dynamic_module_type_module_buffer val = {cfg->credential, cfg->credential_len};
  bool ok = envoy_dynamic_module_callback_credential_injector_set_header(
      envoy_ptr, str_buf("authorization"), val);
  pthread_mutex_unlock(&cfg->mu);
  return ok ? envoy_dynamic_module_type_credential_injector_result_Injected
            : envoy_dynamic_module_type_credential_injector_result_Failed;
}
