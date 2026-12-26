#pragma once

#include "llm/llm.h"

/* Serialize the request sent by the OpenAI-compatible adapter. Caller frees it. */
char *openai_request_json(const llm_request *req, const llm *client, int stream);
