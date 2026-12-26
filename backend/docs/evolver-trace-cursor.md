# Incremental trace history

`GET /v1/trace/history/page?limit=100&after=<cursor>` reads the durable task journal in append order. Omit `after` for the first page. Each result includes `records`, `next_cursor`, `has_more` and `skipped_records`. Save a page cursor only after committing its evidence. Continue while `has_more` is true, including pages with no terminal rows. A partial final journal line stays pending until a line terminator arrives.

Each terminal row contains task ID, status, timestamp, session, and span names, status and timings. The page omits prompts, answers, command text and tool results. The existing `GET /v1/trace/history` interface retains its previous behavior.

The cursor survives process restarts with the original file. HTTP 409 with `TRACE_CURSOR_EXPIRED` reports a rotated, truncated, or changed journal. Investigate the gap before authorizing a fresh cursor. Nonzero `skipped_records` reports malformed complete lines encountered during the bounded scan. An individual record larger than 32 MiB returns HTTP 422 with `TRACE_RECORD_TOO_LARGE` when the next page starts at that record. The server leaves the cursor at that position.
