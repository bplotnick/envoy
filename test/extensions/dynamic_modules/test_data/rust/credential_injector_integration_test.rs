//! Integration test module for credential injector dynamic modules.
//!
//! Dispatches by `credential_injector_name`:
//! - `inject` (or empty): injects `authorization` from `credential_injector_config` (defaulting to
//!   `Bearer default-token`), returning `AlreadyExists` when `overwrite` is false and the header
//!   already exists.
//! - `header_ops`: echoes `x-test-input` into `x-dynamic-module-echo`, appends two values to
//!   `x-dynamic-module-added`, removes `x-remove-me`, and sets `authorization`.
//! - `always_already_exists`: unconditionally returns `AlreadyExists`.
//! - `fail_with_error`: returns `Failed` with the configured error message.
//! - `fail_no_error`: returns `Failed` with no error message.
//! - `async_http_callout`: holds init while fetching an initial credential from `token_cluster`.
//! - `grpc_callout`: holds init while issuing a unary HTTP/2 gRPC callout and reading `grpc-status`
//!   from response trailers.
//! - `timer_refresh`: fetches v1 at init, arms a timer, and refreshes to v2 when the timer fires.
//! - `file_watch`: loads credential from a file path and reloads on filesystem change events.
//! - Any other name is rejected at config creation time.

use envoy_proxy_dynamic_modules_rust_sdk::credential_injector::*;
use envoy_proxy_dynamic_modules_rust_sdk::*;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::RwLock;
use std::time::Duration;

declare_all_init_functions!(init, credential_injector: new_credential_injector_config);

fn init() -> bool {
  true
}

enum Mode {
  Inject,
  HeaderOps,
  AlwaysAlreadyExists,
  FailWithError,
  FailNoError,
  AsyncHttpCallout,
  GrpcCallout,
  TimerRefresh,
  FileWatch,
}

struct TestCredentialInjector {
  mode: Mode,
  config: Vec<u8>,
  ok_counter: Option<EnvoyCounterId>,
  fail_counter: Option<EnvoyCounterId>,
  extra_counter: Option<EnvoyCounterId>,
  timer: Option<Box<dyn EnvoyCredentialInjectorTimer>>,
  fetch_count: AtomicUsize,
  credential: RwLock<Option<Vec<u8>>>,
}

fn read_secret_file(path: &str) -> Option<Vec<u8>> {
  let mut data = std::fs::read(path).ok()?;
  while matches!(data.last(), Some(b'\n' | b'\r')) {
    data.pop();
  }
  if data.is_empty() {
    None
  } else {
    Some(data)
  }
}

fn new_credential_injector_config(
  envoy_config: &mut dyn EnvoyCredentialInjectorConfig,
  name: &str,
  config: &[u8],
) -> Option<Box<dyn CredentialInjectorConfig>> {
  let mode = match name {
    "" | "inject" => Mode::Inject,
    "header_ops" => Mode::HeaderOps,
    "always_already_exists" => Mode::AlwaysAlreadyExists,
    "fail_with_error" => Mode::FailWithError,
    "fail_no_error" => Mode::FailNoError,
    "async_http_callout" => Mode::AsyncHttpCallout,
    "grpc_callout" => Mode::GrpcCallout,
    "timer_refresh" => Mode::TimerRefresh,
    "file_watch" => Mode::FileWatch,
    _ => return None,
  };

  let mut ok_counter = None;
  let mut fail_counter = None;
  let mut extra_counter = None;
  let mut timer = None;
  let mut initial_cred = None;

  match mode {
    Mode::AsyncHttpCallout | Mode::GrpcCallout => {
      ok_counter = envoy_config.define_counter("fetch_succeeded").ok();
      fail_counter = envoy_config.define_counter("fetch_failed").ok();
    },
    Mode::TimerRefresh => {
      ok_counter = envoy_config.define_counter("fetch_succeeded").ok();
      fail_counter = envoy_config.define_counter("fetch_failed").ok();
      extra_counter = envoy_config.define_counter("refresh_count").ok();
      timer = Some(envoy_config.new_timer());
    },
    Mode::FileWatch => {
      extra_counter = envoy_config.define_counter("file_reloaded").ok();
      if let Ok(path) = std::str::from_utf8(config) {
        if !path.is_empty() {
          initial_cred = read_secret_file(path);
          let events = (abi::envoy_dynamic_module_type_file_watcher_event::MovedTo as u32)
            | (abi::envoy_dynamic_module_type_file_watcher_event::Modified as u32);
          envoy_config.add_file_watch(path, events);
        }
      }
    },
    _ => {},
  }

  Some(Box::new(TestCredentialInjector {
    mode,
    config: config.to_vec(),
    ok_counter,
    fail_counter,
    extra_counter,
    timer,
    fetch_count: AtomicUsize::new(0),
    credential: RwLock::new(initial_cred),
  }))
}

impl CredentialInjectorConfig for TestCredentialInjector {
  fn inject(
    &self,
    ctx: &mut CredentialInjectorContext,
    overwrite: bool,
  ) -> CredentialInjectionResult {
    match self.mode {
      Mode::Inject => {
        if !overwrite && ctx.get_header("authorization").is_some() {
          return CredentialInjectionResult::AlreadyExists;
        }
        let token: &[u8] = if self.config.is_empty() {
          b"Bearer default-token"
        } else {
          &self.config
        };
        ctx.set_header("authorization", token);
        CredentialInjectionResult::Injected
      },
      Mode::HeaderOps => {
        if let Some(input) = ctx.get_header("x-test-input") {
          let echoed = input.as_slice().to_vec();
          ctx.set_header("x-dynamic-module-echo", &echoed);
        }
        ctx.add_header("x-dynamic-module-added", b"one");
        ctx.add_header("x-dynamic-module-added", b"two");
        ctx.remove_header("x-remove-me");
        let token: &[u8] = if self.config.is_empty() {
          b"Bearer header-ops-token"
        } else {
          &self.config
        };
        ctx.set_header("authorization", token);
        CredentialInjectionResult::Injected
      },
      Mode::AlwaysAlreadyExists => CredentialInjectionResult::AlreadyExists,
      Mode::FailWithError => {
        let msg = if self.config.is_empty() {
          "custom injection error".to_string()
        } else {
          String::from_utf8_lossy(&self.config).into_owned()
        };
        CredentialInjectionResult::failed(msg)
      },
      Mode::FailNoError => CredentialInjectionResult::Failed(None),
      Mode::AsyncHttpCallout | Mode::GrpcCallout | Mode::TimerRefresh | Mode::FileWatch => {
        if !overwrite && ctx.get_header("authorization").is_some() {
          return CredentialInjectionResult::AlreadyExists;
        }
        let guard = self.credential.read().unwrap();
        match guard.as_deref() {
          Some(token) if !token.is_empty() => {
            if ctx.set_header("authorization", token) {
              CredentialInjectionResult::Injected
            } else {
              CredentialInjectionResult::failed("invalid credential header value")
            }
          },
          _ => CredentialInjectionResult::failed("credential not ready"),
        }
      },
    }
  }

  fn on_init(&self, envoy_config: &dyn EnvoyCredentialInjectorConfig) -> bool {
    match self.mode {
      Mode::AsyncHttpCallout => {
        envoy_config.send_http_callout(
          "token_cluster",
          &[
            (":method", b"GET"),
            (":path", b"/token"),
            (":authority", b"token.internal"),
          ],
          None,
          5000,
        );
        false
      },
      Mode::GrpcCallout => {
        // 5-byte gRPC frame header (compressed=0, length=4) + "enc1".
        let grpc_req: [u8; 9] = [0, 0, 0, 0, 4, b'e', b'n', b'c', b'1'];
        envoy_config.send_http_callout(
          "token_cluster",
          &[
            (":method", b"POST"),
            (":path", b"/DecryptService/Decrypt"),
            (":authority", b"decrypt.internal"),
            ("content-type", b"application/grpc"),
            ("te", b"trailers"),
          ],
          Some(&grpc_req),
          5000,
        );
        false
      },
      Mode::TimerRefresh => {
        envoy_config.send_http_callout(
          "token_cluster",
          &[
            (":method", b"GET"),
            (":path", b"/token/v1"),
            (":authority", b"token.internal"),
          ],
          None,
          5000,
        );
        false
      },
      _ => true,
    }
  }

  fn on_http_callout_done(
    &self,
    envoy_config: &dyn EnvoyCredentialInjectorConfig,
    _callout_id: u64,
    result: abi::envoy_dynamic_module_type_http_callout_result,
    _headers: Option<&[(EnvoyBuffer<'_>, EnvoyBuffer<'_>)]>,
    body: Option<&[EnvoyBuffer<'_>]>,
    trailers: Option<&[(EnvoyBuffer<'_>, EnvoyBuffer<'_>)]>,
  ) {
    if result != abi::envoy_dynamic_module_type_http_callout_result::Success {
      if let Some(id) = self.fail_counter {
        let _ = envoy_config.increment_counter(id, 1);
      }
      envoy_config.signal_init_complete();
      return;
    }

    let mut payload = Vec::new();
    if let Some(chunks) = body {
      for chunk in chunks {
        payload.extend_from_slice(chunk.as_slice());
      }
    }

    match self.mode {
      Mode::GrpcCallout => {
        let grpc_ok = trailers.is_some_and(|ts| {
          ts.iter()
            .any(|(k, v)| k.as_slice() == b"grpc-status" && v.as_slice() == b"0")
        });
        if grpc_ok && payload.len() > 5 {
          *self.credential.write().unwrap() = Some(payload[5 ..].to_vec());
          if let Some(id) = self.ok_counter {
            let _ = envoy_config.increment_counter(id, 1);
          }
        } else if let Some(id) = self.fail_counter {
          let _ = envoy_config.increment_counter(id, 1);
        }
      },
      Mode::AsyncHttpCallout | Mode::TimerRefresh => {
        *self.credential.write().unwrap() = Some(payload);
        if let Some(id) = self.ok_counter {
          let _ = envoy_config.increment_counter(id, 1);
        }
        let count = self.fetch_count.fetch_add(1, Ordering::SeqCst) + 1;
        if matches!(self.mode, Mode::TimerRefresh) {
          if count == 1 {
            if let Some(timer) = &self.timer {
              timer.enable(Duration::from_millis(50));
            }
          } else if let Some(id) = self.extra_counter {
            let _ = envoy_config.increment_counter(id, 1);
          }
        }
      },
      _ => {},
    }

    envoy_config.signal_init_complete();
  }

  fn on_timer_fired(
    &self,
    envoy_config: &dyn EnvoyCredentialInjectorConfig,
    timer: &dyn EnvoyCredentialInjectorTimer,
  ) {
    if matches!(self.mode, Mode::TimerRefresh)
      && self.timer.as_ref().is_some_and(|t| t.id() == timer.id())
    {
      envoy_config.send_http_callout(
        "token_cluster",
        &[
          (":method", b"GET"),
          (":path", b"/token/v2"),
          (":authority", b"token.internal"),
        ],
        None,
        5000,
      );
    }
  }

  fn on_file_changed(
    &self,
    envoy_config: &dyn EnvoyCredentialInjectorConfig,
    _path: &str,
    _events: u32,
  ) {
    if matches!(self.mode, Mode::FileWatch) {
      if let Ok(path) = std::str::from_utf8(&self.config) {
        if let Some(new_cred) = read_secret_file(path) {
          *self.credential.write().unwrap() = Some(new_cred);
          if let Some(id) = self.extra_counter {
            let _ = envoy_config.increment_counter(id, 1);
          }
        }
      }
    }
  }
}
