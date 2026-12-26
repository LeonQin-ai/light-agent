# Agent Evolver lesson import

Set `COA_EVOLVER_LESSON_TOKEN` on the Light Agent service to enable the producer API. It accepts a dedicated token of 32–256 visible ASCII characters. Configure the same value as `LIGHT_AGENT_LESSON_TOKEN` on Agent Evolver. Keep the server's ordinary API key separate. Use the loopback listener for co-located services or a trusted TLS proxy for remote traffic.

`COA_EVOLVER_LESSON_SOURCE` identifies this producer in the memory store and defaults to `agent-evolver`. Keep this identifier stable across restarts. Use separate runtime state for different producer trust domains.

The producer sends the following structured evidence to `POST /v1/memory/evolution-lessons` with its Bearer token.

```json
{
  "run_id": "27",
  "category": "timeout",
  "source_traces": ["trace-a", "trace-b"],
  "historical_result": {"category": "timeout", "observed": 5, "recovered": 4}
}
```

The receiver verifies the configured producer, the evidence schema, and the historical selection threshold. Each lesson requires at least two distinct source traces, at least three held-out observations, and recovery on more than half of them. A successful write returns `ok`, `record_id`, and `duplicate`. An identical source and run is idempotent, including across process restarts. Reusing an ID with different evidence returns HTTP 409.

Light Agent persists the observation in the native Memory OS canonical record directory `<state>/memory/records` and makes the global semantic record available to sessions that include shared memory through Context MMU. The record identifies historical replay, so runtime retry decisions still require their own idempotency check. The input contains identifiers and counters.

Send `{"run_id":"27"}` to `POST /v1/memory/evolution-lessons/revoke` with the same producer token to retire a lesson. The record retains its text and becomes unavailable to Context MMU recall. The response includes `deprecated: true` and the stable `record_id`. A retirement that arrives before the original import is kept as a canonical record. Repeated retirement and late imports return `duplicate: true` and `deprecated: true` for the same producer and run.

Run `python tests/test_evolver_lessons_e2e.py` against a built Light Agent. Use `COA_EVOLVER_TEST_BINARY` if the binary is outside the usual build directory.
