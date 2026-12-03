#ifndef MACRDP_CONFIG_H
#define MACRDP_CONFIG_H

#include <stddef.h>

#include "server.h"

/* Load a macrdp.conf into `cfg`. Keys are the long CLI flag names (bind, port,
 * allow-user, pam-service, reconnect-window, lock-on-release, logout-on-release,
 * ntlm-sam, modifiers, ...); CLI arguments parsed afterward override file values. Lines
 * are "key = value" or "key value"; '#' starts a comment; allow-user is
 * repeatable. String values are kept in static storage for the process lifetime.
 *
 * Returns 0 on success (a missing file is not an error — config is optional),
 * -1 on a read/parse error. Appends allow-user entries into allow[]. */
int macrdp_config_load(const char* path, macrdp_server_config* cfg, const char** allow,
                       size_t allow_cap, size_t* allow_n);

/* Parse config from an in-memory buffer (the fuzzable seam; also used by
 * macrdp_config_load after reading the file). */
void macrdp_config_parse(const char* data, size_t len, macrdp_server_config* cfg,
                         const char** allow, size_t allow_cap, size_t* allow_n);

#endif /* MACRDP_CONFIG_H */
