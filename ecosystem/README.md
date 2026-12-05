# Ecosystem compiler compatibility

`compatibility.json` is the proposed reference lock for the OW ecosystem.
The initial compiler reference is c771589f9bb24926d79e20f7e6c709359d984eb1
(OWLang PR #71). It is a candidate reference, not a certification until the
matrix succeeds. Every downstream source is checked out at an immutable SHA.

The workflow builds the **candidate compiler** from the current checkout on
compiler PRs, pushes to main and weekly scheduled runs. Manual dispatch also
supports the locked reference, enabling a reproducible baseline comparison.
No downstream repository or release is changed by this workflow.

## Coverage (Linux smoke tests)

| Project | Execution mode | Contract |
|---|---|---|
| OWUnit | Interpreter | Assertions and sample |
| flOW | LLVM | Lifecycle and service injection |
| OWCord | LLVM | Offline native system and storage fixtures |
| OWChristmas | LLVM | Offline smoke and first-run config preservation |
| Night | Interpreter | Type checking and lifecycle regression |
| OW Graphics | LLVM | GLFW/OpenGL smoke under Xvfb |
| OW Engine | LLVM | ECS and physics |
| OW UI | LLVM | Headless input and layout core |
| OWler IDE | Toolchain integration | Bundle candidate compiler and run integration tests |

Pure native and native system smoke binaries use ASan/UBSan. The OWCord and
OWChristmas C runtime is linked from the compiler under test. Downstream
source dependency locks are left intact; changing those locks is a separate
migration. No live Discord credentials, production databases or secrets are
needed. The workflow uses read-only repository permissions.

## Running locally

Build the compiler with Maven and install JDK 17 (21 for OWler), Clang,
pkg-config, the native system development libraries and graphics dependencies
listed in the workflow. OWler additionally requires Node.js 22.

```sh
mvn -B -ntp -DskipTests package
bash ecosystem/check.sh OWUnit "$PWD"
bash ecosystem/check.sh OWCord "$PWD"
```

## Updating pins

1. Select the candidate OWLang revision and run its compatibility workflow.
2. Investigate every failed job; compare with the manual reference run.
3. Update downstream revisions deliberately after their migration PRs pass.
4. Advance the reference SHA only after the required matrix is green.
5. Keep existing downstream CI and release validation in place.

## Scope limits

This is a compiler smoke gate, not a complete downstream test suite or
production release certification. Night's JVM integrations are not claimed
to compile natively. OWUnit tests use the interpreter. OWler's desktop
installer, IntelliJ plugin, TextMate grammar, documentation, demos, full
graphics rendering and Windows/macOS packaging need separate checks in
subsequent migration PRs. A green result here does not replace those checks.
