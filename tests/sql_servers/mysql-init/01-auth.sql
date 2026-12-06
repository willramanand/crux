-- Test-only: native password auth so MariaDB Connector/ODBC connects without TLS; PROCESS +
-- CONNECTION_ADMIN so the conformance suite can KILL its own sessions (connection-lost case).
ALTER USER 'crux'@'%' IDENTIFIED WITH mysql_native_password BY 'crux_test_pw_1';
GRANT PROCESS, CONNECTION_ADMIN ON *.* TO 'crux'@'%';

-- N0.8 test-only users covering caching_sha2_password, mysql_native_password, and TLS-required.
CREATE USER IF NOT EXISTS 'crux_sha2'@'%' IDENTIFIED WITH caching_sha2_password BY 'crux_test_pw_1';
GRANT ALL PRIVILEGES ON crux.* TO 'crux_sha2'@'%';
GRANT PROCESS, CONNECTION_ADMIN ON *.* TO 'crux_sha2'@'%';

CREATE USER IF NOT EXISTS 'crux_native'@'%' IDENTIFIED WITH mysql_native_password BY 'crux_test_pw_1';
GRANT ALL PRIVILEGES ON crux.* TO 'crux_native'@'%';
GRANT PROCESS, CONNECTION_ADMIN ON *.* TO 'crux_native'@'%';

CREATE USER IF NOT EXISTS 'crux_tls'@'%' IDENTIFIED WITH caching_sha2_password BY 'crux_test_pw_1' REQUIRE SSL;
GRANT ALL PRIVILEGES ON crux.* TO 'crux_tls'@'%';
GRANT PROCESS, CONNECTION_ADMIN ON *.* TO 'crux_tls'@'%';

FLUSH PRIVILEGES;
