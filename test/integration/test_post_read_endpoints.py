"""Realistic E2E tests for POST/PUT/PATCH/DELETE read endpoints and single-SELECT returns-data (#271)."""

import json
import os
import subprocess
import time

import pytest
import requests

from otel_helpers import flapi_binary, free_port

pytestmark = pytest.mark.standalone_server


def _w(base, rel, text):
    path = os.path.join(base, rel)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)


def _mcp_call(base_url: str, tool_name: str, arguments: dict) -> dict:
    session = requests.Session()
    headers = {"Content-Type": "application/json", "Accept": "application/json"}
    init_resp = session.post(
        f"{base_url}/mcp/jsonrpc",
        json={
            "jsonrpc": "2.0",
            "id": "1",
            "method": "initialize",
            "params": {
                "protocolVersion": "2025-11-25",
                "capabilities": {},
                "clientInfo": {"name": "post-read-test", "version": "1.0"},
            },
        },
        headers=headers,
        timeout=10,
    )
    assert init_resp.status_code == 200, init_resp.text
    sid = init_resp.headers.get("Mcp-Session-Id")
    if sid:
        headers["Mcp-Session-Id"] = sid

    call_resp = session.post(
        f"{base_url}/mcp/jsonrpc",
        json={
            "jsonrpc": "2.0",
            "id": "2",
            "method": "tools/call",
            "params": {"name": tool_name, "arguments": arguments},
        },
        headers=headers,
        timeout=10,
    )
    assert call_resp.status_code == 200, call_resp.text
    payload = call_resp.json()
    assert "error" not in payload, payload
    assert not payload["result"].get("isError", False), payload["result"]
    return payload["result"]


@pytest.fixture(scope="module")
def server(tmp_path_factory):
    tmp = str(tmp_path_factory.mktemp("flapi_post_read"))
    port = free_port()
    db_file = os.path.join(tmp, "catalog.duckdb")

    _w(
        tmp,
        "flapi.yaml",
        f"""\
project-name: post-read-e2e
project-description: POST read endpoints and returns-data E2E test
template:
  path: ./sqls
connections:
  catalog:
    init: |
      ATTACH IF NOT EXISTS '{db_file}' AS catalog;
      CREATE TABLE IF NOT EXISTS catalog.products (
        id INTEGER PRIMARY KEY,
        name VARCHAR NOT NULL,
        category VARCHAR NOT NULL,
        price DOUBLE NOT NULL,
        in_stock BOOLEAN NOT NULL
      );
      INSERT OR REPLACE INTO catalog.products VALUES
        (1, 'Keyboard', 'electronics', 79.50, true),
        (2, 'Monitor', 'electronics', 249.00, true),
        (3, 'Mouse', 'electronics', 35.00, true),
        (4, 'Desk Chair', 'furniture', 310.00, false),
        (5, 'Headset', 'electronics', 120.00, true);
    properties:
      name: catalog
cache:
  backend: ducklake
  ducklake:
    alias: cache
    metadata-path: ./cache.ducklake
    data-path: ./cache_data
mcp:
  enabled: true
""",
    )

    # 1. POST endpoint with explicit operation.type: Read
    _w(
        tmp,
        "sqls/search_read.yaml",
        """\
url-path: /products/search
method: POST
template-source: search_read.sql
connection: [catalog]
operation:
  type: Read
mcp-tool:
  name: search_products_read
  description: Search products via POST Read endpoint
request:
  - field-name: category
    field-in: body
    required: false
    validators:
      - type: string
  - field-name: min_price
    field-in: body
    required: false
    validators:
      - type: double
        min: 0
""",
    )
    _w(
        tmp,
        "sqls/search_read.sql",
        """\
SELECT id, name, category, price, in_stock
FROM catalog.products
WHERE 1=1
{{#params.category}}
  AND category = '{{{ params.category }}}'
{{/params.category}}
{{#params.min_price}}
  AND price >= {{ params.min_price }}
{{/params.min_price}}
ORDER BY id
""",
    )

    # 2. Cached POST endpoint with explicit operation.type: Read (no template-file)
    _w(
        tmp,
        "sqls/search_read_cached.yaml",
        """\
url-path: /products/search-cached
method: POST
template-source: search_read_cached.sql
connection: [catalog]
operation:
  type: Read
cache:
  enabled: true
  table: products_read_cache
  schema: main
request:
  - field-name: category
    field-in: body
    required: false
    validators:
      - type: string
""",
    )
    _w(
        tmp,
        "sqls/search_read_cached.sql",
        """\
SELECT id, name, category, price
FROM catalog.products
{{#params.category}}
WHERE category = '{{{ params.category }}}'
{{/params.category}}
ORDER BY id
""",
    )

    # 3. PUT / PATCH / DELETE with explicit operation.type: Read
    for method in ("PUT", "PATCH", "DELETE"):
        slug = method.lower()
        _w(
            tmp,
            f"sqls/search_{slug}.yaml",
            f"""\
url-path: /products/search-{slug}
method: {method}
template-source: search_read.sql
connection: [catalog]
operation:
  type: Read
request:
  - field-name: category
    field-in: body
    required: false
    validators:
      - type: string
  - field-name: min_price
    field-in: body
    required: false
    validators:
      - type: double
        min: 0
""",
        )

    # 4. POST endpoint with operation.returns-data: true and single-statement SELECT
    _w(
        tmp,
        "sqls/query_returns_data.yaml",
        """\
url-path: /products/query
method: POST
template-source: query_returns_data.sql
connection: [catalog]
operation:
  returns-data: true
mcp-tool:
  name: query_products_returns_data
  description: Query products via POST returns-data single SELECT
request:
  - field-name: category
    field-in: body
    required: true
    validators:
      - type: string
""",
    )
    _w(
        tmp,
        "sqls/query_returns_data.sql",
        """\
SELECT id, name, price
FROM catalog.products
WHERE category = {{ params.category }}
ORDER BY id
""",
    )

    # 5. POST endpoint with operation.returns-data: true and single-statement WITH ... SELECT
    _w(
        tmp,
        "sqls/cte_returns_data.yaml",
        """\
url-path: /products/cte-query
method: POST
template-source: cte_returns_data.sql
connection: [catalog]
operation:
  returns-data: true
mcp-tool:
  name: cte_query_products
  description: Query products via POST returns-data CTE SELECT
request:
  - field-name: min_price
    field-in: body
    required: true
    validators:
      - type: double
        min: 0
""",
    )
    _w(
        tmp,
        "sqls/cte_returns_data.sql",
        """\
WITH expensive AS (
  SELECT id, name, price
  FROM catalog.products
  WHERE price >= {{ params.min_price }}
)
SELECT id, name, price
FROM expensive
ORDER BY id
""",
    )

    log_path = os.path.join(tmp, "server.log")
    log_f = open(log_path, "w")
    proc = subprocess.Popen(
        [flapi_binary(), "-c", os.path.join(tmp, "flapi.yaml"), "-p", str(port), "--log-level", "info"],
        stdout=log_f,
        stderr=subprocess.STDOUT,
        cwd=tmp,
        env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"},
    )
    base = f"http://127.0.0.1:{port}"
    try:
        for _ in range(150):
            if proc.poll() is not None:
                pytest.fail(f"flapi exited early:\n{open(log_path).read()}")
            try:
                h = requests.get(f"{base}/health", timeout=2)
                if h.status_code == 200 and h.json().get("status") == "ready":
                    break
            except requests.RequestException:
                pass
            time.sleep(0.2)
        else:
            pytest.fail(f"flapi did not become ready:\n{open(log_path).read()}")
        yield base
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=30)
        log_f.close()


class TestPostOperationTypeRead:
    """Explicit operation.type: Read on POST/PUT/PATCH/DELETE runs the full read path."""

    def test_post_read_rest_returns_200_paginated_rows(self, server):
        r = requests.post(
            f"{server}/products/search",
            json={"category": "electronics", "min_price": 75.0},
            timeout=10,
        )
        assert r.status_code == 200, f"Expected 200, got {r.status_code}: {r.text}"
        body = r.json()
        assert "rows_affected" not in body, body
        assert body["total_count"] == 3
        assert [row["name"] for row in body["data"]] == ["Keyboard", "Monitor", "Headset"]

    def test_post_read_pagination_and_validators(self, server):
        # Pagination via query params with JSON body filter
        r = requests.post(
            f"{server}/products/search",
            params={"limit": 2, "offset": 1},
            json={"category": "electronics"},
            timeout=10,
        )
        assert r.status_code == 200, r.text
        body = r.json()
        assert body["total_count"] == 4
        assert [row["name"] for row in body["data"]] == ["Monitor", "Mouse"]
        assert "offset=3" in body["next"] and "limit=2" in body["next"]

        # Validator rejects bad double in JSON body
        bad = requests.post(
            f"{server}/products/search",
            json={"min_price": "not-a-number"},
            timeout=10,
        )
        assert bad.status_code == 400, bad.text

        # field-in: body ignores query parameter override
        q_ignored = requests.post(
            f"{server}/products/search",
            params={"category": "furniture"},
            json={"min_price": 200.0},
            timeout=10,
        )
        assert q_ignored.status_code == 200, q_ignored.text
        names = [row["name"] for row in q_ignored.json()["data"]]
        assert names == ["Monitor", "Desk Chair"]

    def test_post_read_with_cache_without_template_file_serves_rows(self, server):
        r = requests.post(f"{server}/products/search-cached", json={}, timeout=10)
        assert r.status_code == 200, r.text
        body = r.json()
        assert body["total_count"] == 5

    @pytest.mark.parametrize("method", ["PUT", "PATCH", "DELETE"])
    def test_put_patch_delete_operation_read(self, server, method):
        r = requests.request(
            method,
            f"{server}/products/search-{method.lower()}",
            json={"category": "furniture"},
            timeout=10,
        )
        assert r.status_code == 200, r.text
        body = r.json()
        assert body["total_count"] == 1
        assert [row["name"] for row in body["data"]] == ["Desk Chair"]

    def test_post_read_mcp_tools_call_returns_rows(self, server):
        result = _mcp_call(server, "search_products_read", {"category": "electronics", "min_price": 100.0})
        text_items = result["content"]
        rows = json.loads(text_items[0]["text"])
        assert [row["name"] for row in rows] == ["Monitor", "Headset"]


class TestPostReturnsDataSingleSelect:
    """operation.returns-data: true on write endpoints returns rows for single SELECT / WITH ... SELECT."""

    def test_single_select_rest_and_mcp(self, server):
        r = requests.post(
            f"{server}/products/query",
            json={"category": "electronics"},
            timeout=10,
        )
        assert r.status_code in (200, 201), r.text
        body = r.json()
        assert body["rows_affected"] == 0
        assert [row["name"] for row in body["data"]] == ["Keyboard", "Monitor", "Mouse", "Headset"]

        mcp_res = _mcp_call(server, "query_products_returns_data", {"category": "furniture"})
        parsed = json.loads(mcp_res["content"][0]["text"])
        assert parsed["rows_affected"] == 0
        assert [row["name"] for row in parsed["data"]] == ["Desk Chair"]

    def test_single_cte_select_rest_and_mcp(self, server):
        r = requests.post(
            f"{server}/products/cte-query",
            json={"min_price": 200.0},
            timeout=10,
        )
        assert r.status_code in (200, 201), r.text
        body = r.json()
        assert body["rows_affected"] == 0
        assert [row["name"] for row in body["data"]] == ["Monitor", "Desk Chair"]

        mcp_res = _mcp_call(server, "cte_query_products", {"min_price": 240.0})
        parsed = json.loads(mcp_res["content"][0]["text"])
        assert parsed["rows_affected"] == 0
        assert [row["name"] for row in parsed["data"]] == ["Monitor", "Desk Chair"]


def test_post_read_malformed_body_rejected_and_next_does_not_leak(tmp_path):
    """CC-03 & CC-04: malformed/non-object JSON returns 400; next omits body/header params & URL-encodes query."""
    port = free_port()
    _w(
        str(tmp_path),
        "flapi.yaml",
        """\
project-name: post-read-hardening
project-description: test
template:
  path: ./sqls
connections:
  mem:
    properties:
      database: ':memory:'
""",
    )
    _w(
        str(tmp_path),
        "sqls/search.yaml",
        """\
url-path: /search
method: POST
template-source: search.sql
connection: [mem]
operation:
  type: Read
request:
  - field-name: tag
    field-in: query
    required: false
    validators:
      - type: string
  - field-name: secret_filter
    field-in: body
    required: false
    validators:
      - type: string
  - field-name: x-tenant
    field-in: header
    required: false
    validators:
      - type: string
""",
    )
    _w(
        str(tmp_path),
        "sqls/search.sql",
        """\
SELECT i AS id, '{{{ params.tag }}}' AS tag, '{{{ params.secret_filter }}}' AS sf
FROM range(5) t(i)
ORDER BY i
""",
    )
    _w(
        str(tmp_path),
        "sqls/merge_ret.yaml",
        """\
url-path: /merge-ret
method: POST
template-source: merge_ret.sql
connection: [mem]
operation:
  type: Write
  returns-data: true
  transaction: false
""",
    )
    _w(
        str(tmp_path),
        "sqls/merge_ret.sql",
        """\
CREATE TEMP TABLE IF NOT EXISTS _m_items (id INT PRIMARY KEY, name VARCHAR);
MERGE INTO _m_items AS t
USING (VALUES (1, 'one'), (2, 'two')) AS s(id, name)
ON t.id = s.id
WHEN MATCHED THEN UPDATE SET name = s.name
WHEN NOT MATCHED THEN INSERT (id, name) VALUES (s.id, s.name)
RETURNING t.id, t.name;
""",
    )

    log_path = tmp_path / "server.log"
    proc = subprocess.Popen(
        [flapi_binary(), "-c", str(tmp_path / "flapi.yaml"), "-p", str(port), "--log-level", "warning"],
        stdout=open(log_path, "w"),
        stderr=subprocess.STDOUT,
        cwd=str(tmp_path),
        env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"},
    )
    base = f"http://127.0.0.1:{port}"
    try:
        for _ in range(150):
            if proc.poll() is not None:
                pytest.fail(log_path.read_text())
            try:
                if requests.get(f"{base}/health/live", timeout=2).status_code == 200:
                    break
            except requests.RequestException:
                pass
            time.sleep(0.15)

        # CC-04: malformed / non-object JSON must return 400 (not 200 unfiltered)
        for bad_payload in ('{bad json', '[1, 2]', '"just-a-string"', '123'):
            r_bad = requests.post(
                f"{base}/search",
                data=bad_payload,
                headers={"Content-Type": "application/json"},
                timeout=10,
            )
            assert r_bad.status_code == 400, f"{bad_payload!r} -> {r_bad.status_code}: {r_bad.text}"

        # CC-03: next and X-Next must NOT leak body/header params and must URL-encode query params
        r_ok = requests.post(
            f"{base}/search",
            params={"limit": 2, "offset": 0, "tag": "a&b=c+d"},
            headers={"x-tenant": "tenant-secret-val"},
            json={"secret_filter": "body-secret-val", "undeclared_secret": "extra-secret-val"},
            timeout=10,
        )
        assert r_ok.status_code == 200, r_ok.text
        body = r_ok.json()
        for link in (body["next"], r_ok.headers.get("X-Next", "")):
            assert "offset=2" in link, link
            assert "limit=2" in link, link
            assert "tag=a%26b%3Dc%2Bd" in link, link
            for leaked in (
                "secret_filter",
                "body-secret-val",
                "undeclared_secret",
                "extra-secret-val",
                "x-tenant",
                "tenant-secret-val",
            ):
                assert leaked not in link, f"leaked {leaked!r} in {link!r}"

        # CC-06: MERGE INTO ... RETURNING populates rows_affected and data
        r_merge = requests.post(f"{base}/merge-ret", json={}, timeout=10)
        assert r_merge.status_code in (200, 201), r_merge.text
        m_body = r_merge.json()
        assert m_body["rows_affected"] == 2, m_body
        assert len(m_body.get("data", [])) == 2, m_body
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=15)
