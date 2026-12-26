"""Every configuration under examples/ starts, serves, and serves the same after a restart (#321).

The configurations are found by globbing, so an example nobody wrote a case for fails
test_every_example_is_accounted_for. Each one runs unmodified on the real binary, in its own copy of
examples/. What needs somebody else's account (SAP, BigQuery, Azure) is started or validated as far
as it gets without one, and is listed in NEEDS_A_REAL_SYSTEM; nothing is skipped silently.
"""
import functools
import http.server
import pathlib
import re
import shutil
import subprocess
import sys
import threading
import time

import jwt
import pytest

from flapi_process import TOKEN, FlapiProcess
from otel_helpers import flapi_binary
from test_embed_host import embed_host_binary
from test_remote_templates_s3 import bucket, s3_env  # noqa: F401

pytestmark = [pytest.mark.standalone_server, pytest.mark.timeout(600),
              pytest.mark.skipif(sys.platform == "win32", reason="POSIX shell and signals")]

EXAMPLES = pathlib.Path(__file__).resolve().parents[2] / "examples"
ADMIN = ("admin", "secret")
JWT_SECRET = "an-example-jwt-secret-of-sufficient-length"

# Endpoints whose data lives in a system the test machine has no account for.
NEEDS_A_REAL_SYSTEM = {
    "/sap/flights": "SAP ABAP system", "flight_list": "SAP ABAP system",
    "/customers": "BigQuery project", "/customers/create": "BigQuery project",
}


@pytest.fixture(scope="module")
def home(tmp_path_factory):
    """One HOME for the module: extensions are downloaded once, and the persistent secret that
    examples/flapi.yaml creates stays out of the real ~/.duckdb."""
    return tmp_path_factory.mktemp("home")


@pytest.fixture
def project(tmp_path):
    """examples/ as a checkout has it: the server starts from its parent directory."""
    ignore = shutil.ignore_patterns("*.ducklake*", "cache", "flapi_cache.db*")
    shutil.copytree(EXAMPLES, tmp_path / "examples", ignore=ignore)
    return tmp_path


# ── what each example is asked ────────────────────────────────────────────────────────────────────

def rows(response):
    """The rows of an answer: `data`, or the whole body of an unpaginated endpoint."""
    body = response.json()
    return body if isinstance(body, list) else body["data"]


def northwind_and_customers(server):
    """examples/flapi.yaml and flapi-test.yaml: the same endpoints, answers as {endpoint: body}."""
    rest = {
        "GET /northwind/products/": server.get("/northwind/products/?product_name=Chai"),
        "GET /northwind/products/:product_id": server.get("/northwind/products/1"),
        "/northwind/customers/": server.get("/northwind/customers/?country=USA"),
        "/northwind/orders/": server.get("/northwind/orders/?order_id=10248"),
        "/northwind/products/search": server.request(
            "POST", "/northwind/products/search?limit=5&offset=0", json={"min_price": 20.0, "category_id": 1}),
        "/customers/": server.get("/customers/?segment=AUTOMOBILE", auth=ADMIN),
    }
    answers = {name: rows(r) for name, r in rest.items()}
    for name, found in answers.items():
        assert found, f"{name} answered no rows"
    server.get("/customers/", expect=401)

    created = server.request("POST", "/northwind/products/", expect=None,
                             json={"product_name": "Restart Tea", "supplier_id": 1, "category_id": 1})
    assert created.status_code in (200, 201), created.text
    product = rows(created)[0]
    key = next(v for k, v in product.items() if k.lower() in ("productid", "product_id"))
    server.request("PUT", f"/northwind/products/{key}", json={"product_name": "Restart Coffee", "unit_price": "9.99"})
    assert "Restart Coffee" in server.get(f"/northwind/products/{key}").text
    server.request("DELETE", f"/northwind/products/{key}")
    assert rows(server.get(f"/northwind/products/{key}")) == []

    basic = {"Authorization": "Basic YWRtaW46c2VjcmV0"}  # admin:secret, as in examples/README.md
    answers["customer_lookup"] = server.tool("customer_lookup", {"segment": "BUILDING"}, headers=basic)["content"]
    answers["northwind_products_catalog"] = server.tool("northwind_products_catalog", {"min_price": 50})["content"]
    answers["customer_schema"] = server.mcp("resources/read", {"uri": "flapi://customer_schema"})["contents"]
    answers["customer_data_analysis"] = server.mcp(
        "prompts/get", {"name": "customer_data_analysis", "arguments": {"segment": "BUILDING"}})["messages"]
    return {**answers, "POST /northwind/products/": None, "PUT /northwind/products/:product_id": None,
            "DELETE /northwind/products/:product_id": None}


def hardened(server):
    def bearer(audience):
        claims = {"iss": "flapi", "aud": audience, "sub": "ana", "roles": ["analyst"], "exp": int(time.time()) + 600}
        return {"Authorization": "Bearer " + jwt.encode(claims, JWT_SECRET, algorithm="HS256")}

    server.get("/customers/summary", expect=401)
    server.get("/customers/summary", expect=401, headers=bearer("flapi-mcp"))  # the other surface's audience
    rest = server.get("/customers/summary?segment=BUILDING", headers=bearer("flapi-api")).json()
    assert rest["data"]
    tool = server.tool("hardened_customers_summary", {"segment": "BUILDING"}, headers=bearer("flapi-mcp"))
    return {"/customers/summary": [rest, tool["content"]]}


def dashboards(server):
    view = {"tab": "overview", "vars": {"segment": "AUTOMOBILE", "min_balance": 5000}}
    opened = server.tool("open_dashboard", {"dashboard": "sales_overview", "view": view})
    description = server.mcp("resources/read", {"uri": "flapi://dashboards/sales_overview"})
    assert "segment_summary" in str(description)
    return {"open_dashboard": opened["content"][0], "description": description}


def writes(server):
    """Every write is in the cached read endpoint's next answer."""
    user = ("api_user", "secret")

    def customers():
        return {c["customer_id"]: (c["name"], c["email"]) for c in rows(server.get("/customers"))}

    server.request("POST", "/customers", expect=401, json={"name": "Eve", "email": "eve@example.com"})
    made = server.request("POST", "/customers", expect=201, auth=user, json={"name": "Ada", "email": "ada@example.com"})
    key = rows(made)[0]["customer_id"]
    assert customers()[key] == ("Ada", "ada@example.com")
    server.request("PUT", f"/customers/{key}", auth=user, json={"name": "Ada L."})
    assert customers()[key] == ("Ada L.", "ada@example.com")
    server.request("PATCH", f"/customers/{key}", auth=user, json={"email": "ada@example.org"})
    assert customers()[key] == ("Ada L.", "ada@example.org")
    server.request("DELETE", "/orders/1", auth=user)
    assert rows(server.get("/orders")) == [{"order_id": 2, "item": "mouse"}]
    # The first start makes customer 1, the second finds it and makes customer 2.
    assert sorted(customers()) == list(range(1, key + 1)), "customers are kept over a restart"
    return dict.fromkeys(["GET /customers", "POST /customers", "PUT /customers/:customer_id",
                          "PATCH /customers/:customer_id", "/orders", "/orders/:order_id"])


def host_orders(server):
    rows = server.get("/orders").json()["data"]
    assert [r["order_id"] for r in rows] == [1, 2, 3]
    return {"/orders": rows}


def nothing_local(server):
    """Every endpoint of this example needs a real system; the server still has to start."""
    return {}


SERVED = {
    "flapi.yaml": northwind_and_customers,
    "flapi-test.yaml": northwind_and_customers,
    "flapi-hardened.yaml": hardened,
    "flapi-bigquery-procedure.yaml": nothing_local,
    "mcp-apps/flapi.yaml": dashboards,
    "embed_host/flapi.yaml": host_orders,
    "data/write-examples/flapi.yaml": writes,
}
# template.path is somebody's bucket or website: a local stand-in serves the templates.
REMOTE = {"flapi-s3.yaml", "flapi-gcs.yaml", "cloud-native/flapi-s3.yaml", "cloud-native/flapi-https.yaml"}
# No local stand-in for Azure Blob Storage: the configuration is validated with local templates.
VALIDATED = {"flapi-azure.yaml", "cloud-native/flapi-azure.yaml"}


def test_every_example_is_accounted_for():
    found = {str(p.relative_to(EXAMPLES)) for p in EXAMPLES.rglob("flapi*.yaml")}
    assert found == set(SERVED) | REMOTE | VALIDATED


def start(name, project, home):
    env = {"HOME": str(home), "JWT_SECRET": JWT_SECRET, "OIDC_CLIENT_SECRET": "unused", "AWS_REGION": "eu-central-1"}
    config, cwd = f"examples/{name}", project
    env["API_PASSWORD"] = "secret"
    if name.startswith(("mcp-apps/", "data/write-examples/")):  # started from their own directory
        config, cwd = "flapi.yaml", (project / "examples" / name).parent
    if name.startswith("embed_host/"):  # a host program, not flapi, runs this one
        return FlapiProcess(config, cwd, env=env, binary=embed_host_binary(),
                            program_args=["--config", config, "--port", "{port}"])
    return FlapiProcess(config, cwd, env=env)


@pytest.mark.parametrize("name", sorted(SERVED))
def test_example_serves_and_survives_a_restart(name, project, home):
    answers = []
    for _ in range(2):
        with start(name, project, home) as server:
            server.wait_for("/health")
            answers.append(SERVED[name](server))
            if not name.startswith("embed_host/"):  # the host program has no config service
                served = set(server.config("GET", "/endpoints").json() or {})
                left_out = served - set(answers[-1]) - set(NEEDS_A_REAL_SYSTEM)
                assert not left_out, f"{name} serves endpoints this test never calls: {left_out}"
            assert server.stop() == 0, server.log()[-3000:]
    assert answers[0] == answers[1]


DUCKLAKE = """
cache:
  backend: ducklake
  ducklake:
    metadata-path: ./cache.ducklake
    data-path: ./cache_data
"""


def on_ducklake(name, text):
    """The same example with its cache tables in DuckLake: its own commented block, where it has one."""
    if "\n# cache:\n#   backend: ducklake\n" not in text:
        assert not re.search(r"^cache:", text, re.M), name
        return text + DUCKLAKE
    native, block = re.search(r"^cache:\n(?:[ ].*\n)+", text, re.M), re.search(r"^# cache:\n(?:#   .*\n)+", text, re.M)
    return text.replace(native[0], "").replace(block[0], re.sub(r"^# ", "", block[0], flags=re.M))


@pytest.mark.parametrize("name", ["flapi.yaml", "data/write-examples/flapi.yaml"])
def test_cached_example_serves_the_same_from_ducklake(name, project, home):
    config = project / "examples" / name
    config.write_text(on_ducklake(name, config.read_text()))
    for _ in range(2):
        with start(name, project, home) as server:
            server.wait_for("/health")
            shown = server.config("GET", "/project").json()
            assert shown["cache"]["backend"] == "ducklake"
            SERVED[name](server)
            assert server.stop() == 0, server.log()[-3000:]
    assert list(project.rglob("*.ducklake")) and not list(project.rglob("flapi_cache.db"))


# ── templates in a bucket or on a website ─────────────────────────────────────────────────────────

REMOTE_ENDPOINT = """\
url-path: /remote/customers
method: GET
template-source: remote.sql
connection: [{connection}]
"""


@pytest.fixture
def website(tmp_path):
    """A plain web server: no directory listing, so flAPI reads manifest.txt."""
    root = tmp_path / "website"
    root.mkdir()
    handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=str(root))
    httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    yield root, f"http://127.0.0.1:{httpd.server_address[1]}"
    httpd.shutdown()


@pytest.mark.parametrize("name", sorted(REMOTE))
def test_remote_example_loads_its_templates_and_serves(name, project, home, website, request):
    config = project / "examples" / name
    text = config.read_text()
    path = re.search(r"^  path: (\S+)$", text, re.M).group(1)
    env = {"HOME": str(home), "AWS_REGION": "eu-central-1"}
    if path.startswith("https://"):
        root, url = website
        config.write_text(text.replace(path, url + "/sqls/"))
        templates = root / "sqls"
    else:
        root, url = request.getfixturevalue("bucket")
        env.update(s3_env(url) if path.startswith("s3://") else {
            "GCS_ENDPOINT_URL": url, "GCS_ACCESS_KEY_ID": "GOOGTESTKEY", "GCS_SECRET_ACCESS_KEY": "y"})
        templates = pathlib.Path(root, path.split("://", 1)[1])

    connection = next(c for c in ("local-data", "local-parquet", "customers-parquet") if f"  {c}:" in text)
    source = "{{{ conn.path }}}" + ("" if name.startswith("cloud-native/") else "customers.parquet")
    templates.mkdir(parents=True)
    (templates / "remote.yaml").write_text(REMOTE_ENDPOINT.format(connection=connection))
    (templates / "remote.sql").write_text(f"SELECT count(*) AS customers FROM read_parquet('{source}')\n")
    (templates / "manifest.txt").write_text("remote.yaml\n")

    # The data paths are relative to the working directory: ./data/ or ../data/.
    with FlapiProcess(config, config.parent, env=env) as server:
        server.wait_for("/health")
        assert server.get("/remote/customers").json()["data"] == [{"customers": 1500}]


def test_https_example_serves_the_templates_of_this_repository(project, home, website):
    """flapi-https.yaml as shipped, against a copy of what raw.githubusercontent.com serves for main."""
    root, url = website
    shutil.copytree(EXAMPLES / "sqls", root / "DataZooDE/flapi/main/examples/sqls")
    config = project / "examples/cloud-native/flapi-https.yaml"
    config.write_text(config.read_text().replace("  path: https://raw.githubusercontent.com/", f"  path: {url}/"))
    with FlapiProcess(config, config.parent, env={"HOME": str(home)}) as server:
        server.wait_for("/health")
        found = rows(server.get("/customers/?segment=AUTOMOBILE", auth=ADMIN))
        assert found and {c["segment"]["segment"] for c in found} == {"AUTOMOBILE"}
        basic = {"Authorization": "Basic YWRtaW46c2VjcmV0"}
        assert "BUILDING" in str(server.tool("customer_lookup", {"segment": "BUILDING"}, headers=basic)["content"])


@pytest.mark.parametrize("name", sorted(VALIDATED))
def test_azure_example_is_valid_apart_from_the_account(name, project, home):
    config = project / "examples" / name
    text = config.read_text()
    config.write_text(re.sub(r"^  path: az://\S+$", "  path: ./no-templates", text, count=1, flags=re.M))
    (config.parent / "no-templates").mkdir()
    r = subprocess.run([str(flapi_binary()), "-c", str(config), "--validate-config"], cwd=config.parent,
                       capture_output=True, text=True, timeout=120, env={"HOME": str(home), "PATH": "/usr/bin:/bin"})
    assert r.returncode == 0, r.stdout + r.stderr


# ── the READMEs ───────────────────────────────────────────────────────────────────────────────────

README_STATUS = {  # commands that show a refusal
    "curl http://localhost:8080/customers/": ("401",),
    'curl -u admin:secret "http://localhost:8080/customers/?segment=invalid"': ("400",),
}


def curl_commands(readme):
    for block in re.findall(r"```bash\n(.*?)```", readme.read_text(), re.S):
        yield from re.findall(r"^curl (?:[^'\\\n]|\\\n|'[^']*')*", block, re.M)


@pytest.mark.parametrize("readme,config", [
    ("README.md", "flapi.yaml"), ("sqls/northwind/README.md", "flapi.yaml"), ("mcp-apps/README.md", "mcp-apps/flapi.yaml")])
def test_the_commands_in_the_readme_work(readme, config, project, home):
    commands = list(curl_commands(EXAMPLES / readme))
    assert commands
    with start(config, project, home) as server:
        server.wait_for("/health")
        for command in commands:
            shown = command.split("| jq")[0].strip()
            if "text/event-stream" in shown:  # stays open by design
                continue
            run = re.sub(r"^curl ", "curl -s -w '\\\\n%{http_code}' ", shown)
            run = run.replace("localhost:8080", f"127.0.0.1:{server.port}").replace("dev-secret", TOKEN)
            out = subprocess.run(["bash", "-c", run], cwd=project, capture_output=True, text=True, timeout=60).stdout
            body, _, status = out.rpartition("\n")
            assert status in README_STATUS.get(shown, ("200", "201")), f"{readme}: {shown}\n{out}\n{server.log()[-2000:]}"
            for useless in ('"isError":true', '"error":{', '"data":[]'):
                assert useless not in body, f"{readme}: {shown}\n{body}"
