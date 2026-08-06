#ifndef PICOHOST_DNS_REGISTRATION_H
#define PICOHOST_DNS_REGISTRATION_H

#include <stdbool.h>
#include <stdint.h>

#define PICOHOST_DNS_URL_MAX     511
#define PICOHOST_DNS_NAME_MAX    255
#define PICOHOST_DNS_ADDRESS_MAX  63
#define PICOHOST_DNS_PATH_MAX    511

typedef struct {
    const char *api_url;
    const char *name;
    const char *address;
    const char *bearer_file;
    uint32_t refresh_seconds;
} picohost_dns_registration_config_t;

int picohost_dns_registration_validate(
    const picohost_dns_registration_config_t *config);
int picohost_dns_registration_start(
    const picohost_dns_registration_config_t *config);
void picohost_dns_registration_stop(void);

/* Standalone label/name validation, shared with the cluster-bootstrap
 * name derivation (bootstrap + per-node record names) so both callers
 * agree on picodns's naming limits without duplicating the check. */
bool picohost_dns_name_valid(const char *name);

/* One-shot direct record reconcile (register), reusing the exact same
 * HTTP/token request path as the periodic registration worker above —
 * see dns_registration.c's dns_request()/read_bearer_token(). This is
 * how cluster-bootstrap ownership healing (re)points the stable
 * bootstrap record without running a second background thread.
 *
 * Returns the HTTP status code (>=100) on a completed request, or -1
 * on a transport/validation failure (errno set). When the request
 * completed, *out_conflict is set to true iff the server responded
 * 409 (record owned by a different principal). */
int picohost_dns_reconcile(const char *api_url, const char *bearer_file,
                           const char *name, const char *address,
                           bool *out_conflict);

#endif
