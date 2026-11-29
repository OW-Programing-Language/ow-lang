# Native C FFI (experimental)

Declare a fixed-arity C symbol with no OW function body:

```ow
extern fn owffi_add(a int, b int) -> int
extern fn owffi_utf8(label string, expected int) -> int

main:
  print: owffi_add(19, 23)
  print: owffi_utf8("OW", 2)
```

Generate LLVM with `ow llvm example.ow example.ll` and link explicitly:

```sh
clang example.ll host.c -o example
./example
```

The first ABI supports signed 32-bit integers and read-only NUL-terminated
UTF-8 input strings, and IEEE-754 double (`float` in OW), with integer or
float results. The native wrapper
keeps managed strings alive during the C call and releases the transferred
reference afterward. C must not retain, modify or free the borrowed pointer.

There is no interpreter fallback. A foreign call through `ow run` fails.
The caller supplies the library or C object at link time. No dynamic library
loading, callbacks, variadic calls, pointer values, structs or void results are provided by this first stage. C declarations must match exactly;
a foreign library is trusted native code, not sandboxed.

Native scalar floats support literals, functions, arithmetic, mixed integer
arithmetic, comparisons and libc printing. Float collections and automatic
numeric coercion across function signatures remain unsupported.

See `examples/native_ffi` and the sanitizer CI workflow.
