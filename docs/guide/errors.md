# Error Handling & `Option($T)`

Tinoc uses explicit error unions (`E!T`) for recoverable failures and `Option($T)`
for optional values. There are no exceptions and no inferred `!T` error unions.

## Declaring & Returning Errors
```tinoc
pub enum ParseErr : error {
    Empty,
    Overflow,
    BadByte,
}

proc parse_digit(b: u8): ParseErr!u8 {
    if b < 48 or b > 57 {
        return ParseErr.BadByte;
    }
    return b - 48;
}
```

## Propagating (`try`) & Handling (`catch`)
```tinoc
proc parse_two(a: u8, b: u8): ParseErr!u8 {
    let hi: u8 = try parse_digit(a);
    let lo: u8 = try parse_digit(b);
    return hi * 10 + lo;
}

proc safe_parse(a: u8, b: u8): u8 {
    // Fallback value
    let v1: u8 = parse_two(a, b) catch 0;
    // Block with captured error value (must return/break/continue for non-void)
    let v2: u8 = parse_two(a, b) catch -> e {
        let _ = @error_name(e);
        return v1;
    };
    return v2;
}
```
- `errdefer` cleans up resources only on error return:
  ```tinoc
  mut f = try fs.File.create("out.txt");
  errdefer f.close();
  ```
- `@cast(E, int)` is rejected for error enums (`enum E : error`).

## `Option($T)` (`std.option`)
```tinoc
import std.option : Option;

let a: Option(i32) = Option(i32).some(42);
let b: Option(i32) = Option(i32).none();
if a.is_some() {
    let x: i32 = a.unwrap();       // traps if none
    let y: i32 = b.unwrap_or(x);   // safe fallback
    let _ = y;
}
```
Key methods: `some`, `none`, `from_ptr`, `is_some`, `is_none`, `unwrap`, `unwrap_or`,
`or_else`, `and_then`, `map`, `filter`, `replace`, `take`, `clear`, `eq`.
*(Note: `expect` does not exist — use `unwrap` or `unwrap_or`.)*
