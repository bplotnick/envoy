Added a dynamic modules credential injector extension
(``envoy.http.injected_credentials.dynamic_modules``) for the HTTP credential injector filter. A
module implements ``envoy_dynamic_module_on_credential_injector_config_new``,
``envoy_dynamic_module_on_credential_injector_config_destroy``, and
``envoy_dynamic_module_on_credential_injector_inject``, and can read and mutate HTTP request
headers and report error details via the ``envoy_dynamic_module_callback_credential_injector_*``
callbacks. The Rust SDK exposes this through the ``credential_injector:`` arm of
``declare_all_init_functions!``, ``CredentialInjectorConfig``, ``CredentialInjectorContext``, and
``CredentialInjectionResult``.
