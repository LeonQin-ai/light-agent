#pragma once

#define EVOLVER_OVERVIEW_PATH "/v1/evolution/overview"
#define EVOLVER_RETRY_PATH "/v1/capabilities/retry-eligibility"
#define EVOLVER_FILE_READ_RETRY_SPAN "evolver.file_read.retry"

/* Validated, loopback-only origin for native retry, or NULL when disabled. */
const char *evolver_retry_service(void);

/* Read a bounded, allowlisted status snapshot. The caller frees the JSON. */
char *evolver_overview_json(void);
