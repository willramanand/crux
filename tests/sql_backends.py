"""Live std::sql backends for tests and benchmarks: ODBC connection strings and native wire URLs
per backend, or None plus the reason it is unavailable (no ODBC driver registered, container not
running, not Windows).

Server databases come from tests/sql_servers/docker-compose.yml (`python scripts/sql_servers.py up`).
Nothing here starts containers: the default suite never needs Docker, and every live test skips with
the reason this module gives.

Credentials below are the TEST-ONLY throwaway passwords of the compose file (127.0.0.1 only).
"""
import os
import re
import shutil
import socket
import subprocess

COMPOSE_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "sql_servers", "docker-compose.yml")
CERTS_DIR = os.path.join(os.path.dirname(COMPOSE_FILE), "certs")
CA_CERT = os.path.join(CERTS_DIR, "ca.crt")

# Fixed host ports from docker-compose.yml.
PORTS = {"postgres": 55432, "mysql": 53306, "mariadb": 53307, "mssql": 51433}

# Native wire driver backends (N0.8): use URLs directly without an ODBC driver.
NATIVE_BACKENDS = ("pg_native", "mysql_native", "mariadb_native", "tds_native")

# Map backend name -> compose service name (when backed by a container).
SERVER_OF = {
    "mssql": "mssql",
    "postgres": "postgres",
    "mysql": "mysql",
    "pg_native": "postgres",
    "mysql_native": "mysql",
    "mariadb_native": "mariadb",
    "tds_native": "mssql",
}

# Backends of the conformance suite, in run order. `sqlite` needs nothing; `mssql_localdb` needs
# Windows + SQL Server LocalDB; ODBC server backends need a container plus the matching ODBC driver;
# `*_native` backends need only the container (URL connection, no ODBC driver required).
BACKENDS = (
    "sqlite",
    "mssql_localdb",
    "mssql",
    "postgres",
    "mysql",
    "pg_native",
    "mysql_native",
    "mariadb_native",
    "tds_native",
)

# Preferred ODBC driver names per server, best first (64-bit names as registered on Windows).
DRIVERS = {
    "mssql": ("ODBC Driver 18 for SQL Server", "ODBC Driver 17 for SQL Server"),
    "postgres": ("PostgreSQL Unicode(x64)", "PostgreSQL Unicode"),
    "mysql": ("MariaDB ODBC 3.2 Driver", "MariaDB ODBC 3.1 Driver", "MariaDB ODBC 3.0 Driver",
              "MySQL ODBC 9.5 Unicode Driver", "MySQL ODBC 9.1 Unicode Driver",
              "MySQL ODBC 8.4 Unicode Driver", "MySQL ODBC 8.0 Unicode Driver"),
}

_DRIVER_CACHE = []
_LOCALDB = []


def installed_odbc_drivers():
    """Names of the registered ODBC drivers (Windows registry, or `odbcinst -q -d` elsewhere)."""
    if _DRIVER_CACHE:
        return _DRIVER_CACHE[0]
    names = set()
    if os.name == "nt":
        import winreg
        try:
            key = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\ODBC\ODBCINST.INI\ODBC Drivers")
        except OSError:
            key = None
        if key is not None:
            i = 0
            while True:
                try:
                    name, value, _ = winreg.EnumValue(key, i)
                except OSError:
                    break
                if str(value).lower() == "installed":
                    names.add(name)
                i += 1
            winreg.CloseKey(key)
    elif shutil.which("odbcinst"):
        try:
            out = subprocess.run(["odbcinst", "-q", "-d"], capture_output=True, text=True, timeout=10, check=False)
            for line in out.stdout.splitlines():
                line = line.strip()
                if line.startswith("[") and line.endswith("]"):
                    names.add(line[1:-1])
        except (OSError, subprocess.TimeoutExpired):
            pass
    _DRIVER_CACHE.append(names)
    return names


def pick_driver(server):
    """First installed driver for `server` (`mssql`, `postgres`, `mysql`), else None. Exact preferred
    names first, then any newer version of the same family (e.g. "MariaDB ODBC 3.3 Driver")."""
    installed = installed_odbc_drivers()
    for name in DRIVERS[server]:
        if name in installed:
            return name
    families = {"mssql": (r"^ODBC Driver \d+ for SQL Server$",),
                "postgres": (r"^PostgreSQL Unicode",),
                "mysql": (r"^MariaDB ODBC [\d.]+ Driver$", r"^MySQL ODBC [\d.]+ Unicode Driver$")}
    for pattern in families[server]:
        hits = sorted((n for n in installed if re.match(pattern, n)), reverse=True)
        if hits:
            return hits[0]
    return None


def port_open(port, timeout=0.5):
    """True when something accepts TCP connections on 127.0.0.1:`port`."""
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=timeout):
            return True
    except OSError:
        return False


def localdb_conn_str():
    """ODBC connection string for the SQL Server LocalDB default instance, or None (no Windows, no
    LocalDB, or no "ODBC Driver 18/17 for SQL Server"). Starts the instance once (no install)."""
    if _LOCALDB:
        return _LOCALDB[0]
    found = None
    if os.name == "nt" and shutil.which("sqllocaldb"):
        driver = pick_driver("mssql")
        if driver:
            try:
                started = subprocess.run(["sqllocaldb", "start", "MSSQLLocalDB"], capture_output=True, text=True,
                                         timeout=120, check=False)
                if started.returncode == 0:
                    found = (f"Driver={{{driver}}};Server=(localdb)\\MSSQLLocalDB;Trusted_Connection=yes;"
                             "TrustServerCertificate=yes;")
            except (OSError, subprocess.TimeoutExpired):
                found = None
    _LOCALDB.append(found)
    return found


def conn_str(backend):
    """(connection string or native URL, None) for `backend`, or (None, reason) when it is unavailable.
    `sqlite` returns ("", None): the suite opens an in-memory database."""
    if backend == "sqlite":
        return "", None
    if backend == "mssql_localdb":
        s = localdb_conn_str()
        return (s, None) if s else (None, "needs Windows + SQL Server LocalDB + ODBC Driver 17/18 for SQL Server")
    if backend in NATIVE_BACKENDS:
        server = SERVER_OF[backend]
        if not port_open(PORTS[server]):
            hint = "python scripts/sql_servers.py up --mariadb" if server == "mariadb" else "python scripts/sql_servers.py up"
            return None, f"{server} container not running ({hint})"
        if backend == "pg_native":
            return f"postgres://crux:crux_test_pw_1@127.0.0.1:{PORTS['postgres']}/crux", None
        if backend == "mysql_native":
            return f"mysql://crux:crux_test_pw_1@127.0.0.1:{PORTS['mysql']}/crux", None
        if backend == "mariadb_native":
            return f"mysql://crux:crux_test_pw_1@127.0.0.1:{PORTS['mariadb']}/crux", None
        return f"sqlserver://sa:Crux_test_pw_1@127.0.0.1:{PORTS['mssql']}/tempdb", None
    server = backend
    driver = pick_driver(server)
    if driver is None:
        return None, f"no ODBC driver for {server} (one of: {', '.join(DRIVERS[server])})"
    if not port_open(PORTS[server]):
        return None, f"{server} container not running (python scripts/sql_servers.py up)"
    if server == "mssql":
        return (f"Driver={{{driver}}};Server=127.0.0.1,{PORTS['mssql']};Database=tempdb;UID=sa;"
                "PWD=Crux_test_pw_1;Encrypt=no;TrustServerCertificate=yes;"), None
    if server == "postgres":
        # BoolsAsChar=0: BOOLEAN as SQL_BIT; ByteaAsLongVarBinary=1: BYTEA as binary, not text.
        return (f"Driver={{{driver}}};Server=127.0.0.1;Port={PORTS['postgres']};Database=crux;Uid=crux;"
                "Pwd=crux_test_pw_1;BoolsAsChar=0;ByteaAsLongVarBinary=1;UseServerSidePrepare=1;"), None
    # MySQL: utf8mb4 so non-BMP text round-trips; FOUND_ROWS=1 so UPDATE reports matched rows
    # (the other servers' meaning) instead of changed rows.
    return (f"Driver={{{driver}}};Server=127.0.0.1;Port={PORTS['mysql']};Database=crux;User=crux;"
            "Password=crux_test_pw_1;CharSet=utf8mb4;FOUND_ROWS=1;"), None


def admin_conn_str(backend):
    """Connection string with rights to KILL other sessions of `backend` (same as `conn_str` for the
    containers: sa / a user granted CONNECTION_ADMIN / the database owner)."""
    return conn_str(backend)
