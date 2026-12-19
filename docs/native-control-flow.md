# Control flow, boolean operators and globals

These forms behave the same in the interpreter and in LLVM builds.

```ow
global hits int: 0            # one slot shared by every function

fn first_even(limit int) -> int:
  set i: 0
  while: true
    set i: i + 1
    if: i > limit
      break
    if: mod(i, 2) != 0
      continue
    set hits: hits + 1        # writes the global
    return: i
  return: -1

main:
  for word in ["cat", "ox"]:
    if: word == "cat" or (len(word) > 2 and not hits)
      print: word + " " + len(word)
```

- `a or b` binds looser than `a and b`, which binds looser than `not a` and
  comparisons. `and`/`or` evaluate the right side only when it can change the
  result. All three yield `1` or `0`.
- `break` and `continue` act on the innermost loop, also from inside `switch`.
- `for item in array:` evaluates the array once.
- `switch` compares integers or strings natively; cases do not fall through.
- `global name type: value` declares a program-wide variable. Initializers run
  in order (imported files first) before `main`. A parameter with the same name
  shadows it. Native globals accept every native type, including arrays and
  maps, with the usual reference counting.
- `text + number` and `str(number)` produce text; `int(float)` truncates and
  saturates; `mod(a, b)` is the integer remainder.
- Backend errors name the function and the nearest source position.
