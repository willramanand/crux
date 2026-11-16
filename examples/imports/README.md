# Explicit import fixtures

Run from the repository root:

```text
covalc build examples/imports/main.coval -o imports-demo
```

The executable exits with 42. These local, non-generic `Array` and `String` declarations are scalar-backed import fixtures, not standard-library containers or text implementations. They demonstrate the planned public paths without claiming those library APIs exist. The compiler loads only these local fixture modules; no dependencies are fetched.
