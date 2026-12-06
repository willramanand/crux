-- Test-only: native password auth so MariaDB Connector/ODBC connects without TLS; PROCESS +
-- CONNECTION_ADMIN so the conformance suite can KILL its own sessions (connection-lost case).
ALTER USER 'crux'@'%' IDENTIFIED WITH mysql_native_password BY 'crux_test_pw_1';
GRANT PROCESS, CONNECTION_ADMIN ON *.* TO 'crux'@'%';
FLUSH PRIVILEGES;
