#ifndef ONE_DRS_OPERATOR_XRPC_H_
#define ONE_DRS_OPERATOR_XRPC_H_

#include <xmlrpc-c/registry.hpp>
#include <functional>
#include <string>

// Separate conditional entry points: legacy methods retain their signatures.
using OneDRSMethodRegistrar = std::function<void(const std::string&, const xmlrpc_c::methodPtr&)>;

// Register through the native wrapper so method-name admission and the XML-RPC
// dispatcher receive the same complete operator API set.
void register_onedrs_operator_methods(const OneDRSMethodRegistrar& add_method);

#endif
