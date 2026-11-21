# Doc-test fixture: expect-output against a stub compiler

```crux run expect-output
module fixture::hello;

fn main() {
}
```

```output
hello
world
```

```crux run expect-output
module fixture::wrong;

fn main() {
}
```

```output
not hello
```
