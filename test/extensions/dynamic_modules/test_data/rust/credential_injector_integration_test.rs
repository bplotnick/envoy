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
//! - Any other name is rejected at config creation time.

use envoy_proxy_dynamic_modules_rust_sdk::credential_injector::*;
use envoy_proxy_dynamic_modules_rust_sdk::*;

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
}

struct TestCredentialInjector {
  mode: Mode,
  config: Vec<u8>,
}

fn new_credential_injector_config(
  name: &str,
  config: &[u8],
) -> Option<Box<dyn CredentialInjectorConfig>> {
  let mode = match name {
    "" | "inject" => Mode::Inject,
    "header_ops" => Mode::HeaderOps,
    "always_already_exists" => Mode::AlwaysAlreadyExists,
    "fail_with_error" => Mode::FailWithError,
    "fail_no_error" => Mode::FailNoError,
    _ => return None,
  };
  Some(Box::new(TestCredentialInjector {
    mode,
    config: config.to_vec(),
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
    }
  }
}
