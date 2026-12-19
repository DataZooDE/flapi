---
description: Secure flAPI endpoints and MCP tools - Basic, JWT/bearer, OIDC (Google, Azure AD, Keycloak, ...), roles, MCP OAuth - and verify it
argument-hint: "[auth method or identity provider] [which endpoints]"
---

Set up authentication and authorization for flAPI. Request: $ARGUMENTS

Use the `flapi-auth` skill.

1. Find out: who calls the API (people via an IdP, services with a shared secret,
   AI agents over MCP), the identity provider if any, and which endpoints need
   which roles. Read the current `flapi.yaml` and endpoint YAMLs.
2. Recommend one scheme in a sentence and why: OIDC for an existing IdP, bearer JWT
   for service-to-service, Basic only for internal tools. For MCP clients that
   support it, configure OAuth protected-resource metadata.
3. Write the config. REST `auth:` and `mcp.auth` are separate gates: a top-level
   `auth:` block in `flapi.yaml` protects every REST endpoint without its own block
   (an endpoint block replaces it; public endpoints opt out with `auth: {enabled: false}`);
   `roles:` restricts a REST endpoint to callers holding one of the roles (403 otherwise).
   For MCP tools, enable `mcp.auth` and set `allowed-roles` on every tool (without
   `mcp.auth`, tools on role-protected REST endpoints trigger
   `MCP_BYPASSES_REST_AUTH_ROLES`; with `mcp.auth` enabled, tools missing `allowed-roles`
   fail closed with 403 and trigger `MCP_TOOL_NO_ALLOWED_ROLES`). Secrets (JWT
   secret, client secret, password hashes) come from whitelisted environment
   variables, never literals; passwords are PBKDF2 hashes (bcrypt cannot log in).
   For Basic users in AWS Secrets Manager (`from-aws-secretmanager`), configure
   `refresh:` for periodic rotation and/or rotate on demand via
   `POST /api/v1/_config/auth/secrets/refresh`.
   Set `cors.allow-origins` (a `*` with auth prints `CORS_WILDCARD_WITH_AUTH`).
4. Validate (`flapi --validate-config`; read the startup security warnings), start
   the server and prove it with curl:
   - no credentials -> 401
   - valid credentials, wrong role -> 403
   - valid credentials and role -> 200
   and for MCP the same through `/mcp/jsonrpc`.
5. Check rejections are visible: `flapii metrics` shows the 401/403/429 counters.
6. Report what is protected, how to obtain a token, and what to rotate where.
