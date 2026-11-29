# Native objects (experimental)

An explicit `@Native` class opts into the first LLVM object subset:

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

The compiler checks known local object types, lowers fields to checked
integer storage, and dispatches methods statically. Each object owns an
ARC-backed heap allocation. Assignments and method calls reuse existing
native retain/release semantics, so aliases observe mutation and the last
reference frees the allocation. The object cannot escape as a raw array.

Restrictions: public int fields with optional literal defaults; public int
method arguments/results; constructors have no explicit result. Object locals
must first be declared outside control flow. No inheritance, private members,
object-valued fields, external object parameters/results, dynamic dispatch,
cycles, tracing GC or reflection. Ordinary unannotated classes remain
interpreter-only. This is not a full native object model.
