#!/usr/bin/env bash
set -euo pipefail

# N0.8 test-only PostgreSQL setup:
# 1. Install test-only TLS certs into $PGDATA with strict key permissions (0600).
# 2. Configure pg_hba.conf for per-auth-method test users (trust, password, md5, scram-sha-256)
#    while keeping the default `crux` user working for ODBC and healthchecks.
# 3. Create the test-only users.

if [ -f /certs-src/server.key ] && [ -f /certs-src/server.crt ] && [ -f /certs-src/ca.crt ]; then
    cp /certs-src/server.key "$PGDATA/server.key"
    cp /certs-src/server.crt "$PGDATA/server.crt"
    cp /certs-src/ca.crt "$PGDATA/ca.crt"
    chmod 600 "$PGDATA/server.key"
    chmod 644 "$PGDATA/server.crt" "$PGDATA/ca.crt"
fi

cat > "$PGDATA/pg_hba.conf" <<'EOF'
# TYPE  DATABASE        USER            ADDRESS                 METHOD
local   all             all                                     trust
host    all             crux_trust      127.0.0.1/32            trust
host    all             crux_trust      ::1/128                 trust
host    all             crux_trust      0.0.0.0/0               trust
host    all             crux_trust      ::/0                    trust
host    all             crux_pw         0.0.0.0/0               password
host    all             crux_pw         ::/0                    password
host    all             crux_md5        0.0.0.0/0               md5
host    all             crux_md5        ::/0                    md5
host    all             crux_scram      0.0.0.0/0               scram-sha-256
host    all             crux_scram      ::/0                    scram-sha-256
host    all             all             0.0.0.0/0               scram-sha-256
host    all             all             ::/0                    scram-sha-256
EOF

psql -v ON_ERROR_STOP=1 --username "$POSTGRES_USER" --dbname "$POSTGRES_DB" <<'EOSQL'
SET password_encryption = 'scram-sha-256';
CREATE USER crux_scram WITH LOGIN SUPERUSER PASSWORD 'crux_test_pw_1';
CREATE USER crux_pw    WITH LOGIN SUPERUSER PASSWORD 'crux_test_pw_1';
CREATE USER crux_trust WITH LOGIN SUPERUSER PASSWORD 'crux_test_pw_1';

SET password_encryption = 'md5';
CREATE USER crux_md5   WITH LOGIN SUPERUSER PASSWORD 'crux_test_pw_1';
SET password_encryption = 'scram-sha-256';
EOSQL
