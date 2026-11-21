# Doc-test fixture: every block drifted from the compiler

```crux run expect-exit=7
module drift::exit;

fn main(): i32 {
    return 42;
}
```

```crux expect-error=E0999
module drift::error;

fn main(): i32 {
    let a: i32 = true;
    return a;
}
```

```crux expect-error=E0102
module drift::fixed;

fn main(): i32 {
    return 0;
}
```

```crux run expect-panic="division by zero"
module drift::panic;

fn increment(value: u8): u8 {
    return value + 1;
}

fn main() {
    let value = increment(255);
}
```

```crux
module drift::broken;

fn main(): i32 {
    let a: i32 = true;
    return a;
}
```

```crux run bogus-attr
module drift::attr;

fn main() {
}
```
