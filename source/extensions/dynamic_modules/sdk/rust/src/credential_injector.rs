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
//!
//! Modules that fetch or rotate credentials asynchronously (such as via OAuth2, a token service,
//! unary HTTP/2 gRPC, or encrypted files on disk) can use [`EnvoyCredentialInjectorConfig`] on the
//! main thread to initiate HTTP callouts, hold Envoy's init manager until the first credential is
//! ready, schedule timers, watch files for rotation, and emit counters under the filter's stats
//! prefix, publishing refreshed credentials into lock-free shared state read by `inject()`.

use crate::{
  abi,
  bytes_to_module_buffer,
  ffi_export,
  str_to_module_buffer,
  strs_to_module_buffers,
  EnvoyBuffer,
  EnvoyCounterId,
  EnvoyCounterVecId,
};
#[cfg(any(test, feature = "mock"))]
use mockall::*;
use std::ffi::c_void;
use std::ptr;
use std::time::Duration;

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

/// Handle to a main-thread timer owned by a credential injector module.
///
/// Each timer has a unique [`id`](EnvoyCredentialInjectorTimer::id) that is stable for its
/// lifetime, allowing modules with multiple timers to identify which timer fired in
/// [`CredentialInjectorConfig::on_timer_fired`].
///
/// **Threading**: This trait is `Send + Sync` so handles may be stored inside a
/// [`CredentialInjectorConfig`], which Envoy destroys on the main thread. However, `enable`,
/// `disable`, `enabled`, and dropping the handle must only be performed on Envoy's main thread
/// (i.e. inside `config_new`, `on_init`, `on_http_callout_done`, `on_timer_fired`,
/// `on_file_changed`, or `Drop` of the config), never from `inject()` on a worker thread.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyCredentialInjectorTimer: Send + Sync {
  /// Returns a unique opaque identifier for this timer, stable for its lifetime.
  fn id(&self) -> usize;

  /// Arms (or resets) the timer to fire after `delay`. Must be called on the main thread.
  fn enable(&self, delay: Duration);

  /// Disarms the timer without destroying it. Must be called on the main thread.
  fn disable(&self);

  /// Returns `true` if the timer is currently armed. Must be called on the main thread.
  fn enabled(&self) -> bool;
}

/// Owning implementation of [`EnvoyCredentialInjectorTimer`]. Calls `timer_delete` on drop.
struct EnvoyCredentialInjectorTimerImpl {
  raw_ptr: abi::envoy_dynamic_module_type_credential_injector_timer_module_ptr,
}

// SAFETY: The module stores timers in its `Send + Sync` configuration, while Envoy guarantees
// main-thread destruction via `deleteInDispatcherThread` and timer operations run on main thread.
unsafe impl Send for EnvoyCredentialInjectorTimerImpl {}
unsafe impl Sync for EnvoyCredentialInjectorTimerImpl {}

impl Drop for EnvoyCredentialInjectorTimerImpl {
  fn drop(&mut self) {
    unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_timer_delete(self.raw_ptr);
    }
  }
}

impl EnvoyCredentialInjectorTimer for EnvoyCredentialInjectorTimerImpl {
  fn id(&self) -> usize {
    self.raw_ptr as usize
  }

  fn enable(&self, delay: Duration) {
    unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_timer_enable(
        self.raw_ptr,
        delay.as_millis() as u64,
      );
    }
  }

  fn disable(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_timer_disable(self.raw_ptr);
    }
  }

  fn enabled(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_credential_injector_timer_enabled(self.raw_ptr) }
  }
}

/// Non-owning timer reference passed to [`CredentialInjectorConfig::on_timer_fired`].
struct EnvoyCredentialInjectorTimerRef {
  raw_ptr: abi::envoy_dynamic_module_type_credential_injector_timer_module_ptr,
}

// SAFETY: Only used on the main thread during `on_timer_fired`.
unsafe impl Send for EnvoyCredentialInjectorTimerRef {}
unsafe impl Sync for EnvoyCredentialInjectorTimerRef {}

impl EnvoyCredentialInjectorTimer for EnvoyCredentialInjectorTimerRef {
  fn id(&self) -> usize {
    self.raw_ptr as usize
  }

  fn enable(&self, delay: Duration) {
    unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_timer_enable(
        self.raw_ptr,
        delay.as_millis() as u64,
      );
    }
  }

  fn disable(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_timer_disable(self.raw_ptr);
    }
  }

  fn enabled(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_credential_injector_timer_enabled(self.raw_ptr) }
  }
}

impl EnvoyCredentialInjectorTimer for Box<dyn EnvoyCredentialInjectorTimer> {
  fn id(&self) -> usize {
    (**self).id()
  }

  fn enable(&self, delay: Duration) {
    (**self).enable(delay)
  }

  fn disable(&self) {
    (**self).disable()
  }

  fn enabled(&self) -> bool {
    (**self).enabled()
  }
}

/// Envoy-side handle passed to credential injector main-thread configuration and lifecycle hooks.
///
/// Provides HTTP callouts (supporting both HTTP/JSON and unary HTTP/2 gRPC), `Init::Manager`
/// completion signaling, main-thread timers, filesystem watching, and counters scoped under the
/// filter's `stats_prefix`.
#[cfg_attr(any(test, feature = "mock"), automock)]
#[allow(clippy::needless_lifetimes)]
pub trait EnvoyCredentialInjectorConfig {
  /// Initiates an asynchronous HTTP callout through an Envoy cluster on the main thread.
  ///
  /// The response (headers, body chunks, and trailers) is delivered on the main thread to
  /// [`CredentialInjectorConfig::on_http_callout_done`]. `headers` must include `:method`,
  /// `:path`, and `:authority` (or `host`).
  ///
  /// **Important**: `on_http_callout_done` is **only** invoked when this method returns
  /// `Success`. On any non-`Success` result (including `CannotCreateRequest` when Envoy's async
  /// client fails synchronously, such as circuit breaker open or no healthy upstream),
  /// `on_http_callout_done` will not be called; the module must schedule retries and/or call
  /// `signal_init_complete()` directly.
  fn send_http_callout<'a>(
    &self,
    cluster_name: &'a str,
    headers: &[(&'a str, &'a [u8])],
    body: Option<&'a [u8]>,
    timeout_milliseconds: u64,
  ) -> (abi::envoy_dynamic_module_type_http_callout_init_result, u64);

  /// Signals that asynchronous initialization started in [`CredentialInjectorConfig::on_init`] has
  /// completed, unblocking Envoy's `Init::Manager`. Idempotent; safe to call on refreshes.
  fn signal_init_complete(&self);

  /// Defines a new counter scoped under the credential injector's `stats_prefix`.
  ///
  /// Must be called during config creation; later calls return `Frozen`.
  fn define_counter(
    &mut self,
    name: &str,
  ) -> Result<EnvoyCounterId, abi::envoy_dynamic_module_type_metrics_result>;

  /// Defines a new labeled counter vector scoped under the credential injector's `stats_prefix`.
  ///
  /// Must be called during config creation; later calls return `Frozen`.
  fn define_counter_vec<'a>(
    &mut self,
    name: &str,
    label_names: &[&'a str],
  ) -> Result<EnvoyCounterVecId, abi::envoy_dynamic_module_type_metrics_result>;

  /// Increments a counter defined by [`Self::define_counter`].
  fn increment_counter(
    &self,
    id: EnvoyCounterId,
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result>;

  /// Increments a labeled counter vector defined by [`Self::define_counter_vec`].
  fn increment_counter_vec<'a>(
    &self,
    id: EnvoyCounterVecId,
    labels: &[&'a str],
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result>;

  /// Creates a new disabled timer on the main thread.
  fn new_timer(&self) -> Box<dyn EnvoyCredentialInjectorTimer>;

  /// Watches a file or directory on the main thread for changes (`MovedTo = 0x1`,
  /// `Modified = 0x2`, `Created = 0x4`). Notifications arrive via
  /// [`CredentialInjectorConfig::on_file_changed`].
  fn add_file_watch(&self, path: &str, events: u32) -> bool;
}

/// Concrete [`EnvoyCredentialInjectorConfig`] backed by the Envoy ABI pointer.
pub struct EnvoyCredentialInjectorConfigImpl {
  raw: abi::envoy_dynamic_module_type_credential_injector_config_envoy_ptr,
}

impl EnvoyCredentialInjectorConfigImpl {
  /// Creates a new handle wrapping `raw`.
  #[doc(hidden)]
  pub fn new(raw: abi::envoy_dynamic_module_type_credential_injector_config_envoy_ptr) -> Self {
    Self { raw }
  }
}

impl EnvoyCredentialInjectorConfig for EnvoyCredentialInjectorConfigImpl {
  fn send_http_callout<'a>(
    &self,
    cluster_name: &'a str,
    headers: &[(&'a str, &'a [u8])],
    body: Option<&'a [u8]>,
    timeout_milliseconds: u64,
  ) -> (abi::envoy_dynamic_module_type_http_callout_init_result, u64) {
    let body_buf = match body {
      Some(bytes) => bytes_to_module_buffer(bytes),
      None => abi::envoy_dynamic_module_type_module_buffer {
        ptr: ptr::null(),
        length: 0,
      },
    };
    let module_headers: Vec<abi::envoy_dynamic_module_type_module_http_header> = headers
      .iter()
      .map(|(k, v)| abi::envoy_dynamic_module_type_module_http_header {
        key_ptr: k.as_ptr() as *const _,
        key_length: k.len(),
        value_ptr: v.as_ptr() as *const _,
        value_length: v.len(),
      })
      .collect();

    let mut callout_id: u64 = 0;
    let result = unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_config_http_callout(
        self.raw,
        &mut callout_id,
        str_to_module_buffer(cluster_name),
        module_headers.as_ptr() as *mut _,
        module_headers.len(),
        body_buf,
        timeout_milliseconds,
      )
    };
    (result, callout_id)
  }

  fn signal_init_complete(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_config_signal_init_complete(self.raw);
    }
  }

  fn define_counter(
    &mut self,
    name: &str,
  ) -> Result<EnvoyCounterId, abi::envoy_dynamic_module_type_metrics_result> {
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_config_define_counter(
        self.raw,
        str_to_module_buffer(name),
        ptr::null_mut(),
        0,
        &mut id,
      )
    })?;
    Ok(EnvoyCounterId(id))
  }

  fn define_counter_vec(
    &mut self,
    name: &str,
    label_names: &[&str],
  ) -> Result<EnvoyCounterVecId, abi::envoy_dynamic_module_type_metrics_result> {
    let mut label_bufs = strs_to_module_buffers(label_names);
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_config_define_counter(
        self.raw,
        str_to_module_buffer(name),
        label_bufs.as_mut_ptr(),
        label_bufs.len(),
        &mut id,
      )
    })?;
    Ok(EnvoyCounterVecId(id))
  }

  fn increment_counter(
    &self,
    id: EnvoyCounterId,
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result> {
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_config_increment_counter(
        self.raw,
        id.0,
        ptr::null_mut(),
        0,
        value,
      )
    })
  }

  fn increment_counter_vec(
    &self,
    id: EnvoyCounterVecId,
    labels: &[&str],
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result> {
    let mut label_bufs = strs_to_module_buffers(labels);
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_config_increment_counter(
        self.raw,
        id.0,
        label_bufs.as_mut_ptr(),
        label_bufs.len(),
        value,
      )
    })
  }

  fn new_timer(&self) -> Box<dyn EnvoyCredentialInjectorTimer> {
    let timer_ptr =
      unsafe { abi::envoy_dynamic_module_callback_credential_injector_config_timer_new(self.raw) };
    Box::new(EnvoyCredentialInjectorTimerImpl { raw_ptr: timer_ptr })
  }

  fn add_file_watch(&self, path: &str, events: u32) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_credential_injector_config_file_watcher_add_watch(
        self.raw,
        str_to_module_buffer(path),
        events,
      )
    }
  }
}

/// Trait that the dynamic module implements to inject credentials into HTTP request headers.
///
/// The configuration is created once at configuration time on the main thread and is shared by
/// every request handled by every worker thread, so it must be `Send + Sync` and must not rely on
/// unsynchronized interior mutability. It is destroyed on the main thread when the last reference
/// to the filter configuration is released.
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

  /// Called on the main thread when Envoy initializes this credential injector's init target.
  ///
  /// Return `true` if initialization is already complete (the default), or `false` to hold
  /// Envoy's `Init::Manager` until [`EnvoyCredentialInjectorConfig::signal_init_complete`] is
  /// called (for example, after an initial HTTP callout finishes).
  fn on_init(&self, _envoy_config: &dyn EnvoyCredentialInjectorConfig) -> bool {
    true
  }

  /// Called on the main thread when an HTTP callout initiated via
  /// [`EnvoyCredentialInjectorConfig::send_http_callout`] completes.
  ///
  /// `headers`, `body`, and `trailers` are borrowed from Envoy and valid only for the duration of
  /// this call.
  fn on_http_callout_done(
    &self,
    _envoy_config: &dyn EnvoyCredentialInjectorConfig,
    _callout_id: u64,
    _result: abi::envoy_dynamic_module_type_http_callout_result,
    _headers: Option<&[(EnvoyBuffer<'_>, EnvoyBuffer<'_>)]>,
    _body: Option<&[EnvoyBuffer<'_>]>,
    _trailers: Option<&[(EnvoyBuffer<'_>, EnvoyBuffer<'_>)]>,
  ) {
  }

  /// Called on the main thread when a timer created via
  /// [`EnvoyCredentialInjectorConfig::new_timer`] fires.
  fn on_timer_fired(
    &self,
    _envoy_config: &dyn EnvoyCredentialInjectorConfig,
    _timer: &dyn EnvoyCredentialInjectorTimer,
  ) {
  }

  /// Called on the main thread when a file or directory watched via
  /// [`EnvoyCredentialInjectorConfig::add_file_watch`] changes.
  fn on_file_changed(
    &self,
    _envoy_config: &dyn EnvoyCredentialInjectorConfig,
    _path: &str,
    _events: u32,
  ) {
  }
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
    let key_buf = str_to_module_buffer(key);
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
        str_to_module_buffer(key),
        bytes_to_module_buffer(value),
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
        str_to_module_buffer(key),
        bytes_to_module_buffer(value),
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
        str_to_module_buffer(key),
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
    config_envoy_ptr: abi::envoy_dynamic_module_type_credential_injector_config_envoy_ptr,
    name: abi::envoy_dynamic_module_type_envoy_buffer,
    config: abi::envoy_dynamic_module_type_envoy_buffer,
  ) -> *const c_void {
    let name_str =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(name.ptr as *const u8, name.length) };
    let config_bytes = unsafe {
      crate::ffi_helpers::slice_from_raw_or_empty(config.ptr as *const u8, config.length)
    };
    let mut envoy_config = EnvoyCredentialInjectorConfigImpl::new(config_envoy_ptr);

    envoy_dynamic_module_on_credential_injector_config_new_impl(
      &mut envoy_config,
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
pub fn envoy_dynamic_module_on_credential_injector_config_new_impl(
  envoy_config: &mut dyn EnvoyCredentialInjectorConfig,
  name: &str,
  config: &[u8],
  new_fn: &crate::NewCredentialInjectorConfigFunction,
) -> *const c_void {
  match new_fn(envoy_config, name, config) {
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
              str_to_module_buffer(&msg),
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

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_credential_injector_init(
    config_envoy_ptr: abi::envoy_dynamic_module_type_credential_injector_config_envoy_ptr,
    config_ptr: abi::envoy_dynamic_module_type_credential_injector_config_module_ptr,
  ) -> bool {
    let config = unsafe { &*(config_ptr as *const Box<dyn CredentialInjectorConfig>) };
    let envoy_config = EnvoyCredentialInjectorConfigImpl::new(config_envoy_ptr);
    config.on_init(&envoy_config)
  }
  // Do not deadlock Envoy's Init::Manager if a module panics inside on_init.
  on_panic = true
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_credential_injector_http_callout_done(
    config_envoy_ptr: abi::envoy_dynamic_module_type_credential_injector_config_envoy_ptr,
    config_ptr: abi::envoy_dynamic_module_type_credential_injector_config_module_ptr,
    callout_id: u64,
    result: abi::envoy_dynamic_module_type_http_callout_result,
    headers: *const abi::envoy_dynamic_module_type_envoy_http_header,
    headers_size: usize,
    body_chunks: *const abi::envoy_dynamic_module_type_envoy_buffer,
    body_chunks_size: usize,
    trailers: *const abi::envoy_dynamic_module_type_envoy_http_header,
    trailers_size: usize,
  ) {
    let config = unsafe { &*(config_ptr as *const Box<dyn CredentialInjectorConfig>) };
    let envoy_config = EnvoyCredentialInjectorConfigImpl::new(config_envoy_ptr);

    let headers_slice = if headers_size > 0 {
      Some(unsafe {
        crate::ffi_helpers::slice_from_raw_or_empty(
          headers as *const (EnvoyBuffer, EnvoyBuffer),
          headers_size,
        )
      })
    } else {
      None
    };
    let body_slice = if body_chunks_size > 0 {
      Some(unsafe {
        crate::ffi_helpers::slice_from_raw_or_empty(
          body_chunks as *const EnvoyBuffer,
          body_chunks_size,
        )
      })
    } else {
      None
    };
    let trailers_slice = if trailers_size > 0 {
      Some(unsafe {
        crate::ffi_helpers::slice_from_raw_or_empty(
          trailers as *const (EnvoyBuffer, EnvoyBuffer),
          trailers_size,
        )
      })
    } else {
      None
    };

    config.on_http_callout_done(
      &envoy_config,
      callout_id,
      result,
      headers_slice,
      body_slice,
      trailers_slice,
    );
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_credential_injector_timer_fired(
    config_envoy_ptr: abi::envoy_dynamic_module_type_credential_injector_config_envoy_ptr,
    config_ptr: abi::envoy_dynamic_module_type_credential_injector_config_module_ptr,
    timer_ptr: abi::envoy_dynamic_module_type_credential_injector_timer_module_ptr,
  ) {
    let config = unsafe { &*(config_ptr as *const Box<dyn CredentialInjectorConfig>) };
    let envoy_config = EnvoyCredentialInjectorConfigImpl::new(config_envoy_ptr);
    let timer_ref = EnvoyCredentialInjectorTimerRef { raw_ptr: timer_ptr };
    config.on_timer_fired(&envoy_config, &timer_ref);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_credential_injector_file_changed(
    config_envoy_ptr: abi::envoy_dynamic_module_type_credential_injector_config_envoy_ptr,
    config_ptr: abi::envoy_dynamic_module_type_credential_injector_config_module_ptr,
    path: abi::envoy_dynamic_module_type_envoy_buffer,
    events: u32,
  ) {
    let config = unsafe { &*(config_ptr as *const Box<dyn CredentialInjectorConfig>) };
    let envoy_config = EnvoyCredentialInjectorConfigImpl::new(config_envoy_ptr);
    let path_str =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(path.ptr as *const u8, path.length) };
    config.on_file_changed(&envoy_config, path_str.as_ref(), events);
  }
}
