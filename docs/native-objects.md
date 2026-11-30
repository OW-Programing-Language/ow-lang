# Native objects (LLVM AOT)

An explicit `@Native` class opts into the LLVM object runtime:

```ow
@Native
class Counter:
  field value int
  fn new(start int):
    set this.value: start
  fn add(amount int) -> int:
    set this.value: this.value + amount
    return: this.value

main:
  set counter: new Counter(10)
  set alias: counter
  print: alias.add(5)
  print: counter.value
```

The compiler checks nominal class and interface types and emits runtime
class tags. Base-class and interface calls resolve to the concrete override.
Objects use ARC-owned tagged field storage (not raw user-visible dictionaries).
Aliases, typed parameters, returns, and owned reference fields retain/release
references automatically. The last reference releases the object and its fields.

Supported field types: int, float, string and native class/interface references.
Scalar fields have matching literal defaults (zero, 0.0, or empty string if omitted).
Reference fields must be initialized before reading; uninitialized access traps.
A class may have one native superclass and multiple interfaces. An inherited
constructor is selected if the class has no constructor, matching the interpreter.
Private fields/methods are accessible through the `this` receiver only.

`native_is(object,"Class")` returns 1 for a matching concrete class, ancestor,
or implemented interface; otherwise 0. `native_cast(object,"Class")` checks
that relation at runtime and returns the same reference or traps. `==` and `!=`
compare object identity. Explicit narrowing is required; unrelated assignments
are rejected at compilation. Direct object calls/fields may be chained.

ARC supports acyclic strong-reference graphs; a direct or transitive strong
cycle traps rather than silently leaking. This is not a tracing GC. The native
object runtime is single-threaded. Weak/nullable references, reflection, general
object collections, non-literal defaults and multiple concrete inheritance are
not supported. Declare initial object locals outside control-flow blocks.
Ordinary unannotated classes and dependency injection remain interpreter-only.
