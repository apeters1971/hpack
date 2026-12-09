#pragma once

#include <string>

// Mark that this process used the XrdCl client (root:// / xrd:// I/O).
void xrdcl_note_client_use();

// True after xrdcl_note_client_use() was called at least once.
bool xrdcl_client_was_used();

// Flush stdio before process teardown. Safe to call multiple times.
void xrdcl_client_shutdown();

// Terminate immediately after shutdown, skipping C++/DSO global destructors
// that can SEGV after XRootD use (libXrdUtils unload vs iostream teardown).
[[noreturn]] void xrdcl_client_exit(int exit_code);

// Ensure an XRootD file (root:// URL) is online before read access.
// Issues a prepare (stage) request when Stat reports the Offline flag, then
// polls Stat until the file is online. Prints elapsed wait time periodically.
// Returns true when the file is online or was already online; false on error.
bool xrdcl_prepare_file_online(const std::string& url_path);

// Authorization token appended to root:// and xrd:// opens as ?authz=<token>
// (or &authz=<token> when the URL already has a query string). Empty clears it.
void xrdcl_set_authz_token(std::string token);
const std::string& xrdcl_authz_token();

// Append the configured token to a root:// or xrd:// URL. Other paths are unchanged.
std::string xrdcl_url_with_authz(const std::string& url);

// Append the configured token as an opaque query on an XRootD path (Stat/Prepare).
std::string xrdcl_path_with_authz(const std::string& path);

// Replace an authz query value so logs do not print the token.
std::string xrdcl_redact_authz(const std::string& url);

// Parse --authz=TOKEN. Returns true when arg is that option; sets *error on a bad value.
bool parse_authz_cli_arg(const std::string& arg, bool* error);
