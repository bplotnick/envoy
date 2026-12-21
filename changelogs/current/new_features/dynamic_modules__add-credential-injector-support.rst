Added a dynamic modules credential injector extension
(``envoy.http.injected_credentials.dynamic_modules``) for the HTTP credential injector filter. A
module implements ``envoy_dynamic_module_on_credential_injector_config_new``,
``envoy_dynamic_module_on_credential_injector_config_destroy``, and
``envoy_dynamic_module_on_credential_injector_inject``, and optionally
``envoy_dynamic_module_on_credential_injector_init``,
``envoy_dynamic_module_on_credential_injector_http_callout_done``,
``envoy_dynamic_module_on_credential_injector_timer_fired``, and
``envoy_dynamic_module_on_credential_injector_file_changed``. Modules can read and mutate HTTP
request headers and report error details during ``inject``, and use config-level callbacks on the
main thread for Envoy-cluster HTTP callouts (including response trailers for unary HTTP/2 gRPC),
``Init::Manager`` readiness signaling, timers, filesystem watching, and counters scoped under the
filter's ``stats_prefix``. The Rust SDK exposes this through the ``credential_injector:`` arm of
``declare_all_init_functions!``, ``CredentialInjectorConfig``, ``EnvoyCredentialInjectorConfig``,
``EnvoyCredentialInjectorTimer``, ``CredentialInjectorContext``, and ``CredentialInjectionResult``.
