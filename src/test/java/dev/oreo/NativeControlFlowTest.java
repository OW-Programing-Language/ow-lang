package dev.oreo;

import org.junit.Test;

import java.io.ByteArrayOutputStream;
import java.io.PrintStream;
import java.nio.file.Path;

import static org.junit.Assert.*;

/** and/or/not, break/continue, for, switch, unary minus and globals. */
public class NativeControlFlowTest {
    private static Ast.Program parse(String source) {
        return new Parser(new Lexer(source, "control.ow").lexAll()).parseProgram();
    }
    private static String ir(String source) {
        return new LlvmIrGen().generate(parse(source), "control");
    }
    private static String run(Ast.Program program) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        new Interpreter(new PrintStream(out)).run(program);
        return out.toString().replace("\r\n", "\n");
    }
    private static String error(String source) {
        return assertThrows(RuntimeException.class, () -> ir(source)).getMessage();
    }

    @Test public void exampleRunsInTheInterpreter() throws Exception {
        String expected = java.nio.file.Files.readString(Path.of("examples/native_control_flow.expected"))
                .replace("\r\n", "\n");
        assertEquals(expected, run(Loader.load(Path.of("examples/native_control_flow.ow"))));
        assertNotNull(new OwCompiler().llvmIr(Path.of("examples/native_control_flow.ow"), "example"));
    }

    @Test public void logicBranchesInsteadOfEvaluatingBothSides() {
        String ll = ir("fn f() -> int:\n  return: 1\nmain:\n  if: f() and f()\n    print: 1\n");
        assertTrue(ll.contains("logic.right."));
        assertTrue(ll.contains("logic.end."));
    }

    @Test public void localsNeverCollideWithGeneratedNames() {
        String ll = ir("fn f(entry int) -> int:\n  return: entry + 1\nmain:\n  set entry: f(1)\n  set t1: 5\n  print: entry + t1\n");
        assertFalse(ll.substring(ll.indexOf("define i32 @f(")).contains("\nentry:"));
        assertTrue(ll.contains("%t1.v = alloca i32"));
    }

    @Test public void anEarlyReturnReleasesLocalsSetFurtherDownTheLoop() {
        String ll = ir("fn f(n int) -> int:\n  set i: 0\n  while: i < n\n    if: i == 2\n      return: i\n"
                + "    set late: \"a\" + i\n    set i: i + 1\n  return: 0\nmain:\n  print: f(3)\n");
        String f = ll.substring(ll.indexOf("define i32 @f("), ll.indexOf("define i32 @main("));
        String beforeFirstReturn = f.substring(0, f.indexOf("  ret i32"));
        assertTrue(beforeFirstReturn.contains("load %ow.string, %ow.string* %late"));
        assertFalse(ll.contains("release locals"));
    }

    @Test public void branchesMayAllReturnText() {
        String body = "fn name(n int) -> string:\n  switch: n\n    case 1:\n      return: \"one\"\n    default:\n"
                + "      if: n > 1\n        return: \"many\"\n      else:\n        return: \"none\"\nmain:\n  print: name(1) + name(5) + name(0)\n";
        assertNotNull(ir(body));
        assertEquals("onemanynone\n", run(parse(body)));
        assertTrue(error("fn f(n int) -> string:\n  if: n\n    return: \"a\"\nmain:\n  print: f(0)\n").contains("explicit return"));
    }

    @Test public void carriageReturnIsAnEscape() {
        assertEquals("3\n", run(parse("main:\n  print: len(\"a\\r\\n\")\n")));
        assertTrue(ir("main:\n  print: \"a\\r\\n\"\n").contains("a\\0D\\0A"));
    }

    @Test public void managedGlobalsAreRetainedAndReleased() {
        String ll = ir("global g string: \"a\" + \"b\"\nfn f(v string) -> int:\n  set g: v\n  return: 0\nmain:\n  call: f(g)\n");
        assertTrue(ll.contains("@__ow_global_g = internal global %ow.string zeroinitializer"));
        String f = ll.substring(ll.indexOf("define i32 @f("));
        assertTrue(f.indexOf("string_retain") < f.indexOf("string_release"));
    }

    @Test public void globalsAreSharedAndShadowedByParameters() {
        assertEquals("1\n6\n1\n", run(parse("global g int: 0\nfn up() -> int:\n  set g: g + 1\n  return: g\n"
                + "fn other(g int) -> int:\n  set g: g + 1\n  return: g\nmain:\n  print: up()\n  print: other(5)\n  print: g\n")));
    }

    @Test public void globalTypesAreEnforced() {
        assertTrue(error("global g int: \"x\"\nmain:\n  print: g\n").contains("g"));
        assertTrue(error("global g int: 1\nglobal g int: 2\nmain:\n  print: g\n").contains("Duplicate global"));
    }

    @Test public void loopExitsOutsideLoopsAreRejected() {
        assertTrue(error("main:\n  break\n").contains("inside a loop"));
        assertTrue(error("fn f():\n  continue\nmain:\n  print: 1\n").contains("inside a loop"));
    }

    @Test public void backendErrorsNameTheFunctionAndSource() {
        String message = error("fn broken() -> int:\n  return: missing(1)\nmain:\n  print: 1\n");
        assertTrue(message, message.contains("in broken") && message.contains("control.ow:2"));
    }

    @Test public void keywordsStayUsableAsNames() {
        assertEquals("3\n", run(parse("fn not(x):\n  return: x\nmain:\n  set for: 1\n  set not: 2\n  print: for + not\n")));
    }
}
