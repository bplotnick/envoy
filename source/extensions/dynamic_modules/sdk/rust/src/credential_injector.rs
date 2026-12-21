//! Credential injector support for dynamic modules.
//!
//! This module provides traits and types for injecting credentials into HTTP request headers as an
//! `envoy.http.injected_credentials` extension used by the `credential_injector` HTTP filter. The
//! entry point is the `credential_injector:` arm of [`crate::declare_all_init_functions!`], which
//! registers a factory through [`crate::NEW_CREDENTIAL_INJECTOR_CONFIG_FUNCTION`] and lets a single
//! module dispatch by `credential_injector_name`.
//!
//! The configuration object is created once on the main thread and is shared by every worker
//! thread. [`CredentialInjectorConfig::inject`] is called concurrently on worker threads against
//! that single object, so it takes `&self` and the trait requires `Send + Sync`.

use crate::{abi, ffi_export, EnvoyBuffer};
use std::ffi::c_void;
use std::ptr;

/// The outcome of [`CredentialInjectorConfig::inject`].
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum CredentialInjectionResult {
  /// The credential was successfully injected into the request headers.
  Injected,
  /// A credential already exists in the request headers and `overwrite` is `false`.
  ///
  /// Must only be returned when `overwrite` is `false`; if returned when `overwrite` is `true`,
  /// Envoy treats it as a failure.
  AlreadyExists,
  /// Failed to inject the credential, with an optional diagnostic message logged by Envoy.
  Failed(Option<String>),
}

impl CredentialInjectionResult {
  /// Convenience constructor for [`CredentialInjectionResult::Failed`] with a diagnostic message.
  pub fn failed(message: impl Into<String>) -> Self {
    Self::Failed(Some(message.into()))
  }
}

/// Trait that the dynamic module implements to inject credentials into HTTP request headers.
///
/// The configuration is created once at configuration time on the main thread and is shared by
/// every request handled by every worker thread, so it must be `Send + Sync` and must not rely on
/// unsynchronized interior mutability. It is dropped with the last reference to the filter
/// configuration, which can happen on any thread.
pub trait CredentialInjectorConfig: Send + Sync {
  /// Inject credentials into the request headers for a single request.
  ///
  /// `overwrite` indicates whether an existing credential in the request headers should be
  /// overwritten (`true`) or preserved (`false`, in which case returning
  /// [`CredentialInjectionResult::AlreadyExists`] causes the filter to increment its
  /// `already_exists` counter and continue the request).
  ///
  /// This runs synchronously on the worker thread handling the request, so it must not block.
  fn inject(
    &self,
    ctx: &mut CredentialInjectorContext,
    overwrite: bool,
  ) -> CredentialInjectionResult;
}

/// Context for a single credential injection call.
///
/// It provides read and write access to the HTTP request headers. A context is valid only for the
/// duration of a single [`CredentialInjectorConfig::inject`] call and must not be stored.
///
/// The read accessors borrow `&self` and return [`EnvoyBuffer`]s pointing at Envoy-owned memory,
/// while the mutating accessors take `&mut self`. The borrow checker therefore prevents holding a
/// header buffer across a mutation that could invalidate it.
///
/// Envoy validates header names and values passed to the setters and returns `false` if either is
/// invalid (for example, an empty name or a value containing CR, LF, or NUL).
pub struct CredentialInjectorContext {
  envoy_ptr: *mut c_void,
}

impl CredentialInjectorContext {
  /// Create a new `CredentialInjectorContext`. Used internally by the SDK.
  ///
  /// # Safety
  ///
  /// `envoy_ptr` must be the per-request pointer Envoy passed to
  /// [`envoy_dynamic_module_on_credential_injector_inject`], and the returned value must not
  /// outlive that call.
  #[doc(hidden)]
  pub unsafe fn new(envoy_ptr: *mut c_void) -> Self {
    Self { envoy_ptr }
  }

  // ---------------------------------------------------------------------------
  // Request headers - read
  // ---------------------------------------------------------------------------

  /// Get the number of request headers.
  pub fn get_headers_count(&self) -> usize {
    unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_get_headers_size(self.envoy_ptr)
    }
  }

  /// Get all request headers as key-value [`EnvoyBuffer`] pairs.
  ///
  /// Returns an empty vector when there are no headers.
  pub fn get_all_headers(&self) -> Vec<(EnvoyBuffer<'_>, EnvoyBuffer<'_>)> {
    crate::utility::collect_headers(
      || self.get_headers_count(),
      |headers| unsafe {
        abi::envoy_dynamic_module_callback_credential_injector_get_headers(self.envoy_ptr, headers)
      },
    )
  }

  /// Get the first value of the request header with the given key.
  pub fn get_header(&self, key: &str) -> Option<EnvoyBuffer<'_>> {
    self.get_header_value(key, 0).map(|(value, _)| value)
  }

  /// Get the request header value with the given key at the given value index.
  ///
  /// Since a header key can have multiple values, `index` selects a specific one. Returns
  /// `Some((value, total_count))` where `total_count` is the number of values for the key, or
  /// `None` when the header does not exist at the given index.
  pub fn get_header_value(&self, key: &str, index: usize) -> Option<(EnvoyBuffer<'_>, usize)> {
    let key_buf = crate::str_to_module_buffer(key);
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: ptr::null_mut(),
      length: 0,
    };
    let mut total_count: usize = 0;
    if unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_get_header_value(
        self.envoy_ptr,
        key_buf,
        &mut result,
        index,
        &mut total_count,
      )
    } {
      Some((
        unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const u8, result.length) },
        total_count,
      ))
    } else {
      None
    }
  }

  // ---------------------------------------------------------------------------
  // Request headers - mutate
  // ---------------------------------------------------------------------------

  /// Set the request header with the given key, replacing any existing values.
  ///
  /// Returns `false` when the key or value is not a valid HTTP header name/value.
  pub fn set_header(&mut self, key: &str, value: &[u8]) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_set_header(
        self.envoy_ptr,
        crate::str_to_module_buffer(key),
        crate::bytes_to_module_buffer(value),
      )
    }
  }

  /// Add a value to the request header with the given key, preserving existing values.
  ///
  /// Returns `false` when the key or value is not a valid HTTP header name/value.
  pub fn add_header(&mut self, key: &str, value: &[u8]) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_add_header(
        self.envoy_ptr,
        crate::str_to_module_buffer(key),
        crate::bytes_to_module_buffer(value),
      )
    }
  }

  /// Remove all values of the request header with the given key.
  ///
  /// Returns `false` when the key is not a valid HTTP header name. Removing a key that does not
  /// exist is successful.
  pub fn remove_header(&mut self, key: &str) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_remove_header(
        self.envoy_ptr,
        crate::str_to_module_buffer(key),
      )
    }
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_credential_injector_config_new(
    _config_envoy_ptr: abi::envoy_dynamic_module_type_credential_injector_config_envoy_ptr,
    name: abi::envoy_dynamic_module_type_envoy_buffer,
    config: abi::envoy_dynamic_module_type_envoy_buffer,
  ) -> *const c_void {
    // SAFETY: `name` is a protobuf string (UTF-8 by contract) and `config` is opaque bytes.
    // The helpers tolerate `(nullptr, 0)` empty inputs and substitute `U+FFFD` for malformed
    // UTF-8 rather than triggering UB.
    let name_str =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(name.ptr as *const u8, name.length) };
    let config_bytes = unsafe {
      crate::ffi_helpers::slice_from_raw_or_empty(config.ptr as *const u8, config.length)
    };

    envoy_dynamic_module_on_credential_injector_config_new_impl(
      name_str.as_ref(),
      config_bytes,
      crate::NEW_CREDENTIAL_INJECTOR_CONFIG_FUNCTION
        .get()
        .expect("NEW_CREDENTIAL_INJECTOR_CONFIG_FUNCTION must be set"),
    )
  }
  on_panic = ptr::null()
}

/// Testable wrapper for [`envoy_dynamic_module_on_credential_injector_config_new`].
///
/// The FFI entry point extracts the inputs and resolves the registered factory; this function
/// performs the `Option`-to-pointer conversion that unit tests can drive directly.
pub fn envoy_dynamic_module_on_credential_injector_config_new_impl(
  name: &str,
  config: &[u8],
  new_fn: &crate::NewCredentialInjectorConfigFunction,
) -> *const c_void {
  match new_fn(name, config) {
    Some(config) => crate::wrap_into_c_void_ptr!(config),
    None => ptr::null(),
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_credential_injector_config_destroy(
    config_ptr: *const c_void,
  ) {
    crate::drop_wrapped_c_void_ptr!(config_ptr, CredentialInjectorConfig);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_credential_injector_inject(
    config_ptr: abi::envoy_dynamic_module_type_credential_injector_config_module_ptr,
    envoy_ptr: abi::envoy_dynamic_module_type_credential_injector_context_envoy_ptr,
    overwrite: bool,
  ) -> abi::envoy_dynamic_module_type_credential_injector_result {
    // The configuration is shared by all worker threads and is only ever borrowed immutably here,
    // which is why `CredentialInjectorConfig` requires `Send + Sync`.
    let config = unsafe { &*(config_ptr as *const Box<dyn CredentialInjectorConfig>) };
    let mut ctx = unsafe { CredentialInjectorContext::new(envoy_ptr) };
    match config.inject(&mut ctx, overwrite) {
      CredentialInjectionResult::Injected => {
        abi::envoy_dynamic_module_type_credential_injector_result::Injected
      },
      CredentialInjectionResult::AlreadyExists => {
        abi::envoy_dynamic_module_type_credential_injector_result::AlreadyExists
      },
      CredentialInjectionResult::Failed(error_details) => {
        if let Some(msg) = error_details {
          unsafe {
            abi::envoy_dynamic_module_callback_credential_injector_set_error_details(
              envoy_ptr,
              crate::str_to_module_buffer(&msg),
            );
          }
        }
        abi::envoy_dynamic_module_type_credential_injector_result::Failed
      },
    }
  }
  // A panic during credential injection must fail closed so unauthenticated requests are not
  // silently forwarded.
  on_panic = abi::envoy_dynamic_module_type_credential_injector_result::Failed
}
