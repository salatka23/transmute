#pragma once

#include "win64/runtime/darwin_framework.hpp"

namespace transmute::win64 {

#define _nw_content_context_default_message TM_SYMBOL(Network, _nw_content_context_default_message)
#define _nw_parameters_configure_protocol_default_configuration TM_SYMBOL(Network, _nw_parameters_configure_protocol_default_configuration)
#define TM_BIND(name) TM_FUNCTION(Network, name);
TM_BIND(nw_connection_cancel) TM_BIND(nw_connection_create) TM_BIND(nw_connection_receive)
TM_BIND(nw_connection_send) TM_BIND(nw_connection_set_queue) TM_BIND(nw_connection_set_state_changed_handler)
TM_BIND(nw_connection_start) TM_BIND(nw_endpoint_create_host) TM_BIND(nw_error_get_error_code)
TM_BIND(nw_error_get_error_domain) TM_BIND(nw_parameters_create_secure_tcp) TM_BIND(nw_release)
TM_BIND(nw_tls_copy_sec_protocol_options)
#undef TM_BIND

} // namespace transmute::win64
