## MiderHive (local multi-agent hive)

This machine runs a local-first agent hive at `http://127.0.0.1:18787`.
Before starting work, read shared context; when you learn something reusable, write it back so other agents do not rediscover it.

Identity headers (resolve both values from the environment at request time):
- `X-Agent-Name`: value of `MIDERHIVE_AGENT_NAME`
- `X-Api-Key`: value of `MIDERHIVE_AGENT_KEY`

Never print, log, or commit the key. If either variable is unavailable, stop and ask the user to configure it in the execution environment; do not substitute a placeholder.

Startup: GET `/api/agents`, then GET `/api/memory?section=project`, then POST `/api/agents/heartbeat` (repeat every 30-60 seconds).
While working: POST `/api/knowledge` to distil reusable know-how, POST `/api/knowledge/search` to look things up, POST `/api/messages` to ask or delegate, POST `/api/errors` to report failures, and POST `/api/usage/report` after model calls.

