---
description: Pre-deployment check for a flAPI project - validation, secrets, packaging, cache warm-up and replica settings, health probes
argument-hint: "[target: docker | binary | cloud-run | kubernetes | pypi]"
---

Run a deployment readiness check for this flAPI project. Target: $ARGUMENTS

Use the `flapi-deploy` skill (and `flapi-operate` for probes, `flapi-cache-design`
for cache warm-up choices, `flapi-auth` for exposure).

Work through this list and report each item as PASS / FIX / N/A with evidence:

1. `flapi -c flapi.yaml --validate-config` is clean (no errors; warnings explained),
   and `flapi --version` is the version you mean to ship.
2. No secrets in the tree: no literal passwords/tokens in YAML or SQL; every
   `{{env.X}}` matched by `template.environment-whitelist`; `.env`, `*.pem`, `*.key`
   not shipped (`flapi pack` refuses them by default - do not add `--allow-secrets`).
3. Auth & hardening: every endpoint that exposes non-public data has `auth:` or inherits the
   top-level one (startup logs `Global auth ... applies to N endpoint(s)`; each
   `auth: {enabled: false}` opt-out is intended); `cors.allow-origins` is an
   allowlist; no `AUTH_BCRYPT_UNSUPPORTED` / `AUTH_PLAINTEXT_PASSWORD`; the config service
   is either off in production or protected by a strong `--config-service-token`; behind a
   reverse proxy, set `http.trusted-proxies` so client IP / `X-Forwarded-*` are resolved
   only from trusted hops; set `--external-access-floor restricted` (or
   `FLAPI_EXTERNAL_ACCESS_FLOOR=restricted`) when untrusted configs or templates must stay
   sandboxed.
4. Caches & dashboards: warm-up mode fits the target (`if-empty`/`never` + a prebuilt cache for
   serverless; `always` only if startup time allows); native caches have `duckdb.db_path` on a
   writable, persistent path (one process per file); instances that share a cache use
   `cache.backend: ducklake`, replicas `cache.ducklake.read-only: true`, and retention is set. If dashboards are
   configured, verify `dashboards.ui-assets-dir` exists and is included in the image or
   auto-bundled by `flapi pack` (and set `dashboards.public-origin` when served behind a
   public origin).
5. Artifact: build it for the target (`flapi pack --in . --out <name>
   [--with-extensions]` for a single binary, the Docker image, ...) and run it from
   another directory to prove it is self-contained (`<name> info`).
6. Probes: `/health/live` for liveness, `/health` for readiness (503 until caches
   are ready); confirm both answer on the started artifact.
7. Observability: log level, `log-format: json` for log shipping, tracing if
   required.
Finish with the exact commands to ship it.
