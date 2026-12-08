-- Test-only privileges for MariaDB 11 conformance smoke (PROCESS + CONNECTION ADMIN for KILL).
GRANT PROCESS, CONNECTION ADMIN ON *.* TO 'crux'@'%';
FLUSH PRIVILEGES;
