package dev.oreo;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.PrintStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.*;
import javax.sound.sampled.AudioFormat;
import javax.sound.sampled.AudioInputStream;
import javax.sound.sampled.AudioSystem;
import javax.sound.sampled.Clip;
import javax.sound.sampled.DataLine;
import javax.sound.sampled.LineEvent;
import javax.sound.sampled.TargetDataLine;
import org.vosk.Model;
import org.vosk.Recognizer;

public class Interpreter {

    @FunctionalInterface
    public interface InputProvider {
        String readLine(String prompt);
    }

    // ---- Runtime values for OOP ----

    public static final class OwEnumValue {
        public final String enumName;
        public final String variant;
        public final int ordinal;
        OwEnumValue(String enumName, String variant, int ordinal) {
            this.enumName = enumName;
            this.variant = variant;
            this.ordinal = ordinal;
        }
        @Override public boolean equals(Object o) {
            if (!(o instanceof OwEnumValue e)) return false;
            return enumName.equals(e.enumName) && variant.equals(e.variant);
        }
        @Override public int hashCode() { return Objects.hash(enumName, variant); }
        @Override public String toString() { return variant; }
    }

    /** A record / map value: {key: value, ...}, also the row type for the built-in DB. */
    public static final class OwRecord extends LinkedHashMap<String, Object> {}

    /** An explicit HTTP response with a status code (from the `response(...)` builtin). */
    public static final class OwResponse {
        public final int status;
        public final Object body;
        OwResponse(int status, Object body) { this.status = status; this.body = body; }
    }

    public static final class OwObject {
        public final Ast.ClassDecl cls;
        public final Map<String, Object> fields = new HashMap<>();
        OwObject(Ast.ClassDecl cls) { this.cls = cls; }
        @Override public String toString() { return "<" + cls.name + ">"; }
    }

    /** Opaque abstract type: representation is unavailable to other modules. */
    public static final class OwOpaque {
        private final String typeIdentity;
        private final Object representation;
        OwOpaque(String typeIdentity, Object representation) {
            this.typeIdentity = typeIdentity;
            this.representation = representation;
        }
        @Override public String toString() { return "<abstract " + typeIdentity + ">"; }
    }

    /** A public module view: only exports listed in the signature are callable. */
    public static final class OwModule {
        public final String name;
        public final String signature;
        public final String identity;
        public final Map<String, Ast.MethodDecl> definitions;
        public final Map<String, Object> captured;
        public final Map<String, OwModule> children = new LinkedHashMap<>();
        public final Map<String, String> typeAliases;
        OwModule(String name, String signature, List<Ast.MethodDecl> methods,
                 Map<String, Object> captured, Map<String, String> typeAliases,
                 String identity) {
            this.name = name;
            this.signature = signature;
            this.identity = identity;
            this.definitions = new LinkedHashMap<>();
            for (Ast.MethodDecl method : methods) definitions.put(method.name, method);
            this.captured = captured;
            this.typeAliases = typeAliases;
        }
        @Override public String toString() { return "<module " + name + " : " + signature + ">"; }
    }

    /** Existential package: preserves the original module identity while sealing exports. */
    public static final class OwPackedModule {
        final OwModule original;
        final String exposedSignature;
        OwPackedModule(OwModule original, String exposedSignature) {
            this.original = original;
            this.exposedSignature = exposedSignature;
        }
        @Override public String toString() {
            return "<packed module : " + exposedSignature + ">";
        }
    }

    public static final class OwFunctor {
        public final Ast.FunctorDecl declaration;
        public final Map<String, Object> captured;
        OwFunctor(Ast.FunctorDecl declaration, Map<String, Object> captured) {
            this.declaration = declaration;
            this.captured = captured;
        }
        @Override public String toString() { return "<functor " + declaration.name + ">"; }
    }

    /** Dotted native module paths, e.g. Shop.Inventory. */
    public static final class OwNamespace {
        final Map<String, Object> members = new LinkedHashMap<>();
        @Override public String toString() { return "<module namespace>"; }
    }

    private final Map<String, Ast.ModuleTypeDecl> moduleTypes = new LinkedHashMap<>();
    private final Map<String, Ast.FunctorTypeDecl> functorTypes = new LinkedHashMap<>();
    private final Map<String, Ast.FunctorDecl> moduleFunctors = new LinkedHashMap<>();
    private long generativeSerial = 0;

    private final PrintStream out;
    private final InputProvider inputProvider;
    private final Map<String, Ast.FnDecl> functions = new HashMap<>();
    private final Map<String, Ast.ClassDecl> classes = new HashMap<>();
    private final Map<String, Ast.EnumDecl> enums = new HashMap<>();
    private final Map<String, Ast.InterfaceDecl> interfaces = new HashMap<>();
    private final Map<String, Object> globals = new HashMap<>();
    private final Map<String, Ast.GlobalDecl> declaredGlobals = new HashMap<>();
    // OW-native singleton components, scoped to this interpreter instance.
    private final Map<String, OwObject> componentInstances = new LinkedHashMap<>();
    private final Set<String> constructingComponents = new LinkedHashSet<>();
    // Transaction propagation is REQUIRED within an interpreter thread.
    private final ThreadLocal<Integer> transactionalDepth = ThreadLocal.withInitial(() -> 0);
    private final ThreadLocal<Boolean> transactionRollbackOnly =
            ThreadLocal.withInitial(() -> false);

    // built-in database
    private final Map<String, Ast.ModelDecl> models = new HashMap<>();
    private final Map<String, List<OwRecord>> db = new LinkedHashMap<>();
    private boolean dbLoaded = false;

    private UiHost ui; // lazily created (web or native)
    private WebRuntime web; // lazily created
    private final List<RuntimeExtension> extensions = loadRuntimeExtensions();
    private final ThreadLocal<OwRecord> currentRequest = new ThreadLocal<>();
    private final java.util.Random random = new java.util.Random();
    private final java.security.SecureRandom secureRandom = new java.security.SecureRandom();

    public Interpreter(PrintStream out) {
        this(out, consoleInput(out));
    }

    public Interpreter(PrintStream out, InputProvider inputProvider) {
        this.out = out;
        this.inputProvider = inputProvider;
    }

    public PrintStream out() { return out; }

    public List<RuntimeExtension> runtimeExtensions() { return extensions; }

    private static List<RuntimeExtension> loadRuntimeExtensions() {
        List<RuntimeExtension> result = new ArrayList<>();
        for (RuntimeExtension extension : ServiceLoader.load(RuntimeExtension.class))
            result.add(extension);
        return List.copyOf(result);
    }

    private Object invokeExtension(Ast.CallExpr call, Map<String, Object> env) {
        if (call.args.isEmpty()) throw new RuntimeException("extension expects an operation name");
        Object operation = evalExpr(call.args.get(0), env);
        if (!(operation instanceof String name) || name.isBlank())
            throw new RuntimeException("extension operation must be a nonempty string");
        List<Object> arguments = new ArrayList<>();
        for (int i = 1; i < call.args.size(); i++)
            arguments.add(evalExpr(call.args.get(i), env));
        RuntimeExtension matched = null;
        for (RuntimeExtension extension : extensions) {
            if (extension.supports(name)) {
                if (matched != null)
                    throw new RuntimeException("Ambiguous runtime extension operation " + name);
                matched = extension;
            }
        }
        if (matched == null)
            throw new RuntimeException("No installed OW extension supports " + name);
        return matched.invoke(name, List.copyOf(arguments));
    }

    private static InputProvider consoleInput(PrintStream out) {
        BufferedReader in = new BufferedReader(new InputStreamReader(System.in, StandardCharsets.UTF_8));
        return prompt -> {
            out.print(prompt);
            out.flush();
            try {
                String line = in.readLine();
                return line != null ? line : "";
            } catch (IOException e) {
                throw new RuntimeException("Failed to read input", e);
            }
        };
    }

    private void loadProgram(Ast.Program program) {
        for (Ast.FnDecl fn : program.functions) {
            if (functions.containsKey(fn.name)) {
                throw new RuntimeException("Duplicate function: " + fn.name);
            }
            functions.put(fn.name, fn);
        }
        for (Ast.EnumDecl e : program.enums) {
            if (enums.containsKey(e.name)) throw new RuntimeException("Duplicate enum: " + e.name);
            enums.put(e.name, e);
        }
        for (Ast.InterfaceDecl i : program.interfaces) {
            if (interfaces.containsKey(i.name)) throw new RuntimeException("Duplicate interface: " + i.name);
            interfaces.put(i.name, i);
        }
        for (Ast.ClassDecl c : program.classes) {
            if (classes.containsKey(c.name)) throw new RuntimeException("Duplicate class: " + c.name);
            classes.put(c.name, c);
        }
        for (Ast.ModelDecl m : program.models) {
            if (models.containsKey(m.name)) throw new RuntimeException("Duplicate model: " + m.name);
            models.put(m.name, m);
            db.put(m.name, new ArrayList<>());
        }
        // Module signatures are checked before any user code is executed.
        // This is a load-time semantic check, not a general static type checker.
        program = ModuleImplementationExpander.expand(program);
        ModuleTypeChecker.check(program);
        moduleTypes.putAll(ModuleTypeChecker.signatures(program));
        functorTypes.putAll(ModuleTypeChecker.functorSignatures(program));
        // Validate inherited members as well as declarations local to the type.
        for (Ast.ModuleTypeDecl sig : moduleTypes.values()) {
            for (Ast.MethodSig method : sig.methods) {
                for (String type : method.paramTypes) {
                    requireModuleType(type, sig, sig.name + "." + method.name);
                }
                requireModuleType(method.returnType, sig, sig.name + "." + method.name);
            }
        }
        for (Ast.ModuleDecl mod : program.modules) {
            Ast.ModuleTypeDecl signature = moduleTypes.get(mod.signature);
            for (String underlying : mod.typeAliases.values()) {
                // Named path aliases were resolved and cycle-checked by the module checker.
                if (!underlying.contains(".")) {
                    requireKnownType(underlying, mod.name + " type member");
                }
            }
            for (Ast.MethodDecl method : mod.methods) {
                for (String type : method.paramTypes) {
                    requireModuleType(type, signature, mod.name + "." + method.name);
                }
                requireModuleType(method.returnType, signature, mod.name + "." + method.name);
            }
            if (globals.containsKey(mod.name)) {
                throw new RuntimeException("Duplicate module global " + mod.name);
            }
            OwModule nativeValue = new OwModule(mod.name, mod.signature, mod.methods,
                                                new HashMap<>(), mod.typeAliases, mod.name);
            if (mod.name.contains(".")) installModuleAlias(mod.name, nativeValue);
            else globals.put(mod.name, nativeValue);
        }
        // Alias references preserve the exact original OwModule object and
        // its abstract-type identity. Namespaces only expose child paths.
        Map<String, String> resolvedModuleAliases = ModuleTypeChecker.resolvedAliases(program);
        for (Map.Entry<String, String> alias : resolvedModuleAliases.entrySet()) {
            Object original = resolveModulePath(alias.getValue());
            if (!(original instanceof OwModule)) {
                throw new RuntimeException("Unknown aliased module " + alias.getValue());
            }
            installModuleAlias(alias.getKey(), original);
        }
        for (Ast.FunctorDecl functor : program.functors) {
            moduleFunctors.put(functor.name, functor);
            globals.put(functor.name, new OwFunctor(functor, Map.of()));
            Ast.ModuleTypeDecl signature = moduleTypes.get(functor.outputSignature);
            for (String underlying : functor.typeAliases.values()) {
                // The module type checker validates dependent paths such as Arg.token.
                if (!underlying.contains(".")) requireKnownType(underlying, functor.name + " type member");
            }
            for (Ast.MethodDecl method : functor.methods) {
                for (String type : method.paramTypes) {
                    requireModuleType(type, signature, functor.name + "." + method.name);
                }
                requireModuleType(method.returnType, signature, functor.name + "." + method.name);
            }
        }
        // A class may declare an interface only if it supplies every public
        // method with the required arity. Validate before running any main code.
        validateInterfaceImplementations();
        validateComponentGraph();
        if (!models.isEmpty()) loadDb();
        for (Ast.GlobalDecl global : program.globals) {
            if (declaredGlobals.putIfAbsent(global.name, global) != null)
                throw new RuntimeException("Duplicate global: " + global.name);
            Object value = evalExpr(global.value, globals);
            checkType(global.typeName, value, "global '" + global.name + "'");
            globals.put(global.name, value);
        }
    }

    public void run(Ast.Program program) {
        loadProgram(program);
        if (program.mainBody == null) {
            throw new RuntimeException("Program is missing a 'main:' block");
        }
        try {
            execBlock(program.mainBody, globals);
        } finally {
            if (ui != null) ui.shutdown();
            for (RuntimeExtension extension : extensions) {
                try { extension.close(); }
                catch (Exception ex) {
                    out.println("OW extension cleanup failed: " + ex.getClass().getSimpleName());
                }
            }
        }
    }

    /** Execute annotated test functions/methods without a main: block.
     * Class tests receive a new instance each time. CLI exits on nonzero failures.
     */
    public int runTests(Ast.Program program) {
        return runTests(program, null);
    }

    public int runTests(Ast.Program program, String filter) {
        loadProgram(program);
        int passed = 0, failed = 0;
        try {
            Ast.FnDecl beforeFn = null, afterFn = null;
            for (Ast.FnDecl f : program.functions) {
                if (f.annotations.contains("BeforeEach")) {
                    if (beforeFn != null) throw new RuntimeException("Multiple top-level @BeforeEach hooks");
                    beforeFn = f;
                }
                if (f.annotations.contains("AfterEach")) {
                    if (afterFn != null) throw new RuntimeException("Multiple top-level @AfterEach hooks");
                    afterFn = f;
                }
            }
            for (Ast.FnDecl f : program.functions) {
                if (!f.annotations.contains("Test") || (filter != null && !filter.equals(f.name))) continue;
                RuntimeException error = null;
                try {
                    if (!f.params.isEmpty()) throw new RuntimeException("@Test requires zero parameters");
                    if (beforeFn != null) invokeFunction(beforeFn, List.of());
                    invokeFunction(f, List.of());
                } catch (RuntimeException ex) {
                    error = ex;
                } finally {
                    if (afterFn != null) {
                        try { invokeFunction(afterFn, List.of()); }
                        catch (RuntimeException ex) {
                            if (error == null) error = ex;
                            else error.addSuppressed(ex);
                        }
                    }
                }
                if (error == null) {
                    passed++;
                    out.println("[PASS] " + f.name);
                } else {
                    failed++;
                    out.println("[FAIL] " + f.name + ": " + error.getMessage());
                }
            }
            for (Ast.ClassDecl cls : program.classes) {
                Ast.MethodDecl before = null, after = null;
                for (Ast.MethodDecl m : cls.methods) {
                    if (m.annotations.contains("BeforeEach")) {
                        if (before != null) throw new RuntimeException("Multiple @BeforeEach in " + cls.name);
                        before = m;
                    }
                    if (m.annotations.contains("AfterEach")) {
                        if (after != null) throw new RuntimeException("Multiple @AfterEach in " + cls.name);
                        after = m;
                    }
                }
                for (Ast.MethodDecl m : cls.methods) {
                    if (!m.annotations.contains("Test") || (filter != null && !filter.equals(cls.name + "." + m.name))) continue;
                    RuntimeException error = null;
                    OwObject instance = null;
                    try {
                        if (!m.params.isEmpty()) throw new RuntimeException("@Test requires zero parameters");
                        instance = (OwObject) instantiate(new Ast.NewExpr(cls.name, List.of()), globals);
                        if (before != null) invokeMethod(instance, before.name, List.of(), true);
                        invokeMethod(instance, m.name, List.of(), true);
                    } catch (RuntimeException ex) {
                        error = ex;
                    } finally {
                        if (instance != null && after != null) {
                            try { invokeMethod(instance, after.name, List.of(), true); }
                            catch (RuntimeException ex) {
                                if (error == null) error = ex;
                                else error.addSuppressed(ex);
                            }
                        }
                    }
                    if (error == null) {
                        passed++;
                        out.println("[PASS] " + cls.name + "." + m.name);
                    } else {
                        failed++;
                        out.println("[FAIL] " + cls.name + "." + m.name + ": " + error.getMessage());
                    }
                }
            }
            if (passed + failed == 0) {
                out.println(filter == null ? "No @Test functions or methods found." : "No @Test matched filter: " + filter);
                return 1;
            }
            out.println("OW tests: " + passed + " passed, " + failed + " failed.");
            return failed;
        } finally {
            if (ui != null) ui.shutdown();
            for (RuntimeExtension extension : extensions) {
                try { extension.close(); }
                catch (Exception ex) {
                    out.println("OW extension cleanup failed: " + ex.getClass().getSimpleName());
                }
            }
        }
    }

    private Object moduleChild(Object target, String name) {
        if (target instanceof OwNamespace namespace) return namespace.members.get(name);
        if (target instanceof OwModule module) return module.children.get(name);
        return null;
    }

    private void insertModuleChild(Object parent, String name, Object child, String path) {
        if (parent instanceof OwNamespace namespace) {
            if (namespace.members.putIfAbsent(name, child) != null)
                throw new RuntimeException("Duplicate module path " + path);
            return;
        }
        if (parent instanceof OwModule module) {
            if (!(child instanceof OwModule nested))
                throw new RuntimeException("A native module child must be a native module");
            if (module.children.putIfAbsent(name, nested) != null)
                throw new RuntimeException("Duplicate lexical module " + path);
            // The owner can resolve its lexical child locally, regardless of
            // whether the public signature exports that child.
            module.captured.put(name, nested);
            return;
        }
        throw new RuntimeException("Module namespace conflicts with " + path);
    }

    private Object resolveModulePath(String path) {
        String[] parts = path.split("\\.");
        Object current = globals.get(parts[0]);
        for (int i = 1; i < parts.length; i++) {
            current = moduleChild(current, parts[i]);
            if (current == null) return null;
        }
        return current;
    }

    private void installModuleAlias(String path, Object value) {
        String[] parts = path.split("\\.");
        if (parts.length == 1) {
            if (globals.containsKey(path))
                throw new RuntimeException("Duplicate module alias " + path);
            globals.put(path, value);
            return;
        }
        Object current = globals.get(parts[0]);
        if (current == null) {
            current = new OwNamespace();
            globals.put(parts[0], current);
        }
        for (int i = 1; i < parts.length - 1; i++) {
            Object child = moduleChild(current, parts[i]);
            if (child == null) {
                child = new OwNamespace();
                insertModuleChild(current, parts[i], child, path);
            }
            current = child;
        }
        insertModuleChild(current, parts[parts.length - 1], value, path);
    }

    /** Stops a running UI (if any), releasing a blocked ui_run call. Safe to call from any thread. */
    public void stopUi() {
        if (ui != null) ui.shutdown();
    }

    /**
     * Public entry used by the UI/web runtimes to invoke an Ow handler by name.
     * A dotted name like "game.move" dispatches to the method `move` on the global
     * object `game`, so UI handlers can target methods, not just free functions.
     */
    public Object callFunction(String name, List<Object> args) {
        int dot = name.indexOf('.');
        if (dot > 0) {
            String base = name.substring(0, dot);
            String method = name.substring(dot + 1);
            Object target = globals.get(base);
            if (target instanceof OwObject obj) {
                return invokeMethod(obj, method, args, true);
            }
            throw new RuntimeException("Handler '" + name + "': '" + base + "' is not an object");
        }
        Ast.FnDecl fn = functions.get(name);
        if (fn == null) throw new RuntimeException("Unknown function: " + name);
        return invokeFunction(fn, args);
    }

    private static class ReturnSignal extends RuntimeException {
        final Object value;
        ReturnSignal(Object value) { super(null, null, false, false); this.value = value; }
    }

    private static final class LoopSignal extends RuntimeException {
        static final LoopSignal BREAK = new LoopSignal(), CONTINUE = new LoopSignal();
        private LoopSignal() { super(null, null, false, false); }
    }

    private static class ResponseSignal extends RuntimeException {
        final Object value;
        ResponseSignal(Object value) { super(null, null, false, false); this.value = value; }
    }

    /** Runs a route's inline handler body with `req` bound; returns the responded value (or null). */
    public Object runRouteHandler(List<Ast.Stmt> body, OwRecord req) {
        Map<String, Object> env = new HashMap<>();
        env.put("req", req);
        currentRequest.set(req);
        try {
            execBlock(body, env);
            return null;
        } catch (ResponseSignal rs) {
            return rs.value;
        } finally {
            currentRequest.remove();
        }
    }

    private void execBlock(List<Ast.Stmt> body, Map<String, Object> env) {
        for (Ast.Stmt s : body) execStmt(s, env);
    }

    private void execStmt(Ast.Stmt s, Map<String, Object> env) {
        if (s instanceof Ast.SetStmt set) {
            Object value = evalExpr(set.value, env);
            if (set.typeName != null) checkType(set.typeName, value, "variable '" + set.name + "'");
            assign(set.name, value, env);
            return;
        }
        if (s instanceof Ast.SetIndexStmt set) {
            Object target = resolve(set.name, env);
            Object key = evalExpr(set.index, env);
            // Dictionaries: string-keyed insert or update (new keys are added).
            if (target instanceof OwRecord rec) {
                rec.put(mapKey(key), evalExpr(set.value, env));
                return;
            }
            if (target instanceof List<?> list) {
                int index = toIndex(key);
                checkBounds(index, list.size());
                ((List<Object>) list).set(index, evalExpr(set.value, env));
                return;
            }
            throw new RuntimeException("Variable '" + set.name + "' is not an array or dictionary");
        }
        if (s instanceof Ast.SetFieldStmt set) {
            Object target = evalExpr(set.target, env);
            if (target instanceof OwRecord rec) {
                rec.put(set.field, evalExpr(set.value, env));
                return;
            }
            if (!(target instanceof OwObject obj)) {
                throw new RuntimeException("Cannot set field '" + set.field + "' on a non-object");
            }
            Ast.FieldDecl fd = findField(obj.cls, set.field);
            if (fd == null) {
                throw new RuntimeException("Class " + obj.cls.name + " has no field '" + set.field + "'");
            }
            if (fd.isPrivate && env.get("this") != obj) {
                throw new RuntimeException("Field '" + set.field + "' of " + obj.cls.name + " is private");
            }
            Object value = evalExpr(set.value, env);
            if (fd.typeName != null) checkType(fd.typeName, value, "field '" + set.field + "'");
            obj.fields.put(set.field, value);
            return;
        }
        if (s instanceof Ast.PrintStmt p) {
            out.println(formatValue(evalExpr(p.value, env)));
            return;
        }
        if (s instanceof Ast.IfStmt iff) {
            if (truthy(evalExpr(iff.condition, env))) {
                execBlock(iff.thenBody, env);
            } else if (iff.elseBody != null) {
                execBlock(iff.elseBody, env);
            }
            return;
        }
        if (s instanceof Ast.WhileStmt w) {
            while (truthy(evalExpr(w.condition, env))) {
                try {
                    execBlock(w.body, env);
                } catch (LoopSignal signal) {
                    if (signal == LoopSignal.BREAK) break;
                }
            }
            return;
        }
        if (s instanceof Ast.BreakStmt) throw LoopSignal.BREAK;
        if (s instanceof Ast.ContinueStmt) throw LoopSignal.CONTINUE;
        if (s instanceof Ast.TryStmt t) {
            try {
                try {
                    execBlock(t.tryBody, env);
                } catch (ReturnSignal | ResponseSignal | LoopSignal signal) {
                    throw signal; // OW return/respond must not be caught
                } catch (RuntimeException ex) {
                    if (t.catchBody == null) throw ex;
                    String msg = ex.getMessage();
                    assign(t.catchName, msg == null ? "" : msg, env);
                    execBlock(t.catchBody, env);
                }
            } finally {
                if (t.finallyBody != null) execBlock(t.finallyBody, env);
            }
            return;
        }
        if (s instanceof Ast.ThrowStmt thrown) {
            throw new RuntimeException(formatValue(evalExpr(thrown.value, env)));
        }
        if (s instanceof Ast.SwitchStmt sw) {
            Object subject = evalExpr(sw.subject, env);
            for (Ast.CaseClause c : sw.cases) {
                for (Ast.Expr ve : c.values) {
                    if (valuesEqual(subject, evalExpr(ve, env))) {
                        execBlock(c.body, env);
                        return;
                    }
                }
            }
            if (sw.defaultBody != null) execBlock(sw.defaultBody, env);
            return;
        }
        if (s instanceof Ast.SaveStmt save) {
            saveRow(save, env);
            return;
        }
        if (s instanceof Ast.DeleteStmt del) {
            deleteRows(del, env);
            return;
        }
        if (s instanceof Ast.RouteStmt route) {
            if (web == null) web = new WebRuntime(this, out);
            web.register(route.spec, route.body);
            return;
        }
        if (s instanceof Ast.ServeStmt serve) {
            if (web == null) web = new WebRuntime(this, out);
            web.serve(toInt(evalExpr(serve.port, env)));
            return;
        }
        if (s instanceof Ast.RespondStmt resp) {
            throw new ResponseSignal(evalExpr(resp.value, env));
        }
        if (s instanceof Ast.ReturnStmt r) {
            throw new ReturnSignal(evalExpr(r.value, env));
        }
        if (s instanceof Ast.CallStmt c) {
            evalExpr(c.call, env);
            return;
        }
        throw new RuntimeException("Unknown statement: " + s.getClass().getSimpleName());
    }

    // ---- scope helpers (local env with global fallback) ----

    private void assign(String name, Object value, Map<String, Object> env) {
        if (env == globals) { globals.put(name, value); return; }
        // Names introduced with a top-level `global` are shared on purpose;
        // a parameter of the same name still shadows them.
        Ast.GlobalDecl shared = declaredGlobals.get(name);
        if (shared != null && !env.containsKey(name)) {
            checkType(shared.typeName, value, "global '" + name + "'");
            globals.put(name, value);
            return;
        }
        // A `set` inside a function/method targets the local scope: declare it
        // there (or update it if already local). We must NOT fall through to a
        // same-named global, or a callee's local would clobber the caller's
        // variable (e.g. a loop counter named `i`), since top-level `main` runs
        // with env == globals. Reads still see globals via resolve().
        env.put(name, value);
    }

    private Object resolve(String name, Map<String, Object> env) {
        if (env.containsKey(name)) return env.get(name);
        if (globals.containsKey(name)) return globals.get(name);
        throw new RuntimeException("Undefined variable: " + name);
    }

    private boolean isDefined(String name, Map<String, Object> env) {
        return env.containsKey(name) || globals.containsKey(name);
    }

    private Object evalExpr(Ast.Expr e, Map<String, Object> env) {
        if (e instanceof Ast.IntLit i) return i.value;
        if (e instanceof Ast.FloatLit f) return f.value;
        if (e instanceof Ast.StringLit s) return s.value;
        if (e instanceof Ast.BoolLit b) return b.value;
        if (e instanceof Ast.ArrayLit a) {
            List<Object> values = new ArrayList<>(a.elements.size());
            for (Ast.Expr element : a.elements) values.add(evalExpr(element, env));
            return values;
        }
        if (e instanceof Ast.MapLit ml) {
            OwRecord rec = new OwRecord();
            for (int i = 0; i < ml.keys.size(); i++) {
                rec.put(ml.keys.get(i), evalExpr(ml.values.get(i), env));
            }
            return rec;
        }
        if (e instanceof Ast.FindExpr fe) {
            return find(fe, env);
        }
        if (e instanceof Ast.Var v) {
            if (!isDefined(v.name, env)) {
                throw new RuntimeException("Undefined variable: " + v.name);
            }
            return resolve(v.name, env);
        }
        if (e instanceof Ast.IndexExpr idx) {
            Object target = evalExpr(idx.target, env);
            Object key = evalExpr(idx.index, env);
            // Dictionaries: string-keyed lookup. Missing keys raise a clear error;
            // use map_get(dict, key, fallback) for a default instead.
            if (target instanceof OwRecord rec) {
                String k = mapKey(key);
                if (!rec.containsKey(k)) {
                    throw new RuntimeException("Dictionary has no key '" + k + "'");
                }
                return rec.get(k);
            }
            if (target instanceof List<?> list) {
                int index = toIndex(key);
                checkBounds(index, list.size());
                return list.get(index);
            }
            throw new RuntimeException("Indexing requires an array or dictionary");
        }
        if (e instanceof Ast.FieldAccess fa) {
            // EnumName.Variant
            if (fa.target instanceof Ast.Var tv && enums.containsKey(tv.name) && !isDefined(tv.name, env)) {
                return enumValue(tv.name, fa.field);
            }
            Object target = evalExpr(fa.target, env);
            if (target instanceof OwNamespace namespace) {
                if (!namespace.members.containsKey(fa.field))
                    throw new RuntimeException("Unknown nested module " + fa.field);
                return namespace.members.get(fa.field);
            }
            if (target instanceof OwModule module) {
                Ast.ModuleTypeDecl type = moduleTypes.get(module.signature);
                if (type == null || !type.nestedModules.containsKey(fa.field) ||
                        !module.children.containsKey(fa.field)) {
                    throw new RuntimeException("Private or unknown nested module " +
                            module.name + "." + fa.field);
                }
                return module.children.get(fa.field);
            }
            if (target instanceof OwRecord rec) {
                return rec.get(fa.field);
            }
            if (target instanceof OwObject obj) {
                Ast.FieldDecl fd = findField(obj.cls, fa.field);
                if (fd == null) {
                    throw new RuntimeException("Class " + obj.cls.name + " has no field '" + fa.field + "'");
                }
                if (fd.isPrivate && env.get("this") != obj) {
                    throw new RuntimeException("Field '" + fa.field + "' of " + obj.cls.name + " is private");
                }
                return obj.fields.get(fa.field);
            }
            throw new RuntimeException("Cannot read field '" + fa.field + "' of " + formatValue(target));
        }
        if (e instanceof Ast.NewExpr ne) {
            return instantiate(ne, env);
        }
        if (e instanceof Ast.MethodCall mc) {
            Object target = evalExpr(mc.target, env);
            List<Object> args = new ArrayList<>();
            for (Ast.Expr a : mc.args) args.add(evalExpr(a, env));
            if (target instanceof OwModule module) {
                return invokeModuleExport(module, mc.method, args);
            }
            if (!(target instanceof OwObject obj)) {
                throw new RuntimeException("Cannot call method '" + mc.method + "' on " + formatValue(target));
            }
            boolean external = env.get("this") != obj;
            return invokeMethod(obj, mc.method, args, external);
        }
        if (e instanceof Ast.BinOp b) {
            Object l = evalExpr(b.left, env);
            Object r = evalExpr(b.right, env);
            if (b.op.equals("+") && (l instanceof String || r instanceof String)) {
                return formatValue(l) + formatValue(r);
            }
            // If either side is a float, compute in floating point (so `/`
            // gives a real quotient). Two integers keep integer arithmetic —
            // including integer division — so existing programs are unchanged.
            if (l instanceof Double || r instanceof Double) {
                double ld = toDouble(l);
                double rd = toDouble(r);
                return switch (b.op) {
                    case "+" -> ld + rd;
                    case "-" -> ld - rd;
                    case "*" -> ld * rd;
                    case "/" -> {
                        if (rd == 0.0) throw new RuntimeException("Division by zero");
                        yield ld / rd;
                    }
                    default -> throw new RuntimeException("Unknown operator: " + b.op);
                };
            }
            int li = toInt(l);
            int ri = toInt(r);
            return switch (b.op) {
                case "+" -> li + ri;
                case "-" -> li - ri;
                case "*" -> li * ri;
                case "/" -> {
                    if (ri == 0) throw new RuntimeException("Division by zero");
                    yield li / ri;
                }
                default -> throw new RuntimeException("Unknown operator: " + b.op);
            };
        }
        if (e instanceof Ast.Logic logic) {
            boolean left = truthy(evalExpr(logic.left, env));
            return switch (logic.op) {
                case "not" -> left ? 0 : 1;
                case "and" -> left && truthy(evalExpr(logic.right, env)) ? 1 : 0;
                default -> left || truthy(evalExpr(logic.right, env)) ? 1 : 0;
            };
        }
        if (e instanceof Ast.Compare c) {
            Object l = evalExpr(c.left, env);
            Object r = evalExpr(c.right, env);
            return compare(c.op, l, r) ? 1 : 0;
        }
        if (e instanceof Ast.CallExpr call) {
            Object functorValue = env.containsKey(call.name)
                    ? env.get(call.name) : globals.get(call.name);
            if (functorValue instanceof OwFunctor functor) {
                return applyFunctor(functor, call.args, env);
            }
            if (isBuiltin(call.name)) {
                return evalBuiltin(call, env);
            }
            Ast.FnDecl fn = functions.get(call.name);
            if (fn == null) throw new RuntimeException("Unknown function: " + call.name);
            List<Object> args = new ArrayList<>(call.args.size());
            for (Ast.Expr a : call.args) args.add(evalExpr(a, env));
            return invokeFunction(fn, args);
        }
        throw new RuntimeException("Unknown expression: " + e.getClass().getSimpleName());
    }

    /** Apply a first-class functor; argument and result may themselves be functors. */
    private Object applyFunctor(OwFunctor value, List<Ast.Expr> arguments, Map<String, Object> env) {
        Ast.FunctorDecl functor = value.declaration;
        if (arguments.size() != 1) {
            throw new RuntimeException("Functor " + functor.name + " expects exactly one argument");
        }
        Object supplied = evalExpr(arguments.get(0), env);
        if (moduleTypes.containsKey(functor.inputSignature)) {
            if (!(supplied instanceof OwModule module) ||
                    !ModuleTypeChecker.matches(moduleTypes.get(module.signature),
                                               moduleTypes.get(functor.inputSignature))) {
                throw new RuntimeException("Functor " + functor.name +
                        " requires module " + functor.inputSignature + ", got " + formatValue(supplied));
            }
        } else if (functorTypes.containsKey(functor.inputSignature)) {
            if (!(supplied instanceof OwFunctor actual) ||
                    !ModuleTypeChecker.matchesFunctor(actual.declaration,
                            functorTypes.get(functor.inputSignature), moduleTypes)) {
                throw new RuntimeException("Functor " + functor.name +
                        " requires functor " + functor.inputSignature + ", got " + formatValue(supplied));
            }
        } else {
            throw new RuntimeException("Unknown functor input signature " + functor.inputSignature);
        }
        Map<String, Object> captured = new HashMap<>(value.captured);
        captured.put(functor.argument, supplied);
        if (functor.returnedFunctor != null) {
            Object returned = captured.containsKey(functor.returnedFunctor)
                    ? captured.get(functor.returnedFunctor)
                    : globals.get(functor.returnedFunctor);
            if (!(returned instanceof OwFunctor)) {
                throw new RuntimeException("Functor " + functor.name +
                        " returned unknown functor " + functor.returnedFunctor);
            }
            return returned;
        }
        String suppliedIdentity = supplied instanceof OwModule m ? m.identity
                : ((OwFunctor) supplied).declaration.name;
        String identity = functor.generative
                ? functor.name + "#fresh" + (++generativeSerial)
                : functor.name + "(" + suppliedIdentity + ")";
        return new OwModule(functor.name + "(" + suppliedIdentity + ")",
                functor.outputSignature, functor.methods, captured,
                functor.typeAliases, identity);
    }

    private Object invokeFunction(Ast.FnDecl fn, List<Object> args) {
        if (fn.annotations.contains("NativeExtern")) {
            throw new RuntimeException("extern fn " + fn.name + " requires native compilation");
        }
        if (fn.params.size() != args.size()) {
            throw new RuntimeException("Function " + fn.name + " expects "
                    + fn.params.size() + " args, got " + args.size());
        }
        Map<String, Object> local = new HashMap<>();
        for (int i = 0; i < fn.params.size(); i++) {
            local.put(fn.params.get(i), args.get(i));
        }
        try {
            execBlock(fn.body, local);
        } catch (ReturnSignal rs) {
            return rs.value;
        }
        return 0;
    }

    // ---- OOP runtime ----

    private OwEnumValue enumValue(String enumName, String variant) {
        Ast.EnumDecl ed = enums.get(enumName);
        int ord = ed.variants.indexOf(variant);
        if (ord < 0) throw new RuntimeException("Enum " + enumName + " has no variant '" + variant + "'");
        return new OwEnumValue(enumName, variant, ord);
    }

    private Object instantiate(Ast.NewExpr ne, Map<String, Object> env) {
        Ast.ClassDecl cls = classes.get(ne.className);
        if (cls == null) throw new RuntimeException("Unknown class: " + ne.className);
        OwObject obj = new OwObject(cls);
        // initialise fields (including inherited), base classes first
        for (Ast.ClassDecl c : classChain(cls)) {
            for (Ast.FieldDecl f : c.fields) {
                Object init = (f.defaultValue != null) ? evalExpr(f.defaultValue, globals) : 0;
                obj.fields.put(f.name, init);
            }
        }
        List<Object> args = new ArrayList<>();
        for (Ast.Expr a : ne.args) args.add(evalExpr(a, env));
        Ast.MethodDecl ctor = findMethod(cls, "new");
        if (ctor != null) {
            invokeMethodDecl(obj, ctor, args);
        } else if (!args.isEmpty()) {
            throw new RuntimeException("Class " + cls.name + " has no 'new' constructor but got "
                    + args.size() + " argument(s)");
        }
        return obj;
    }

    /** Resolve the nominal identity for an abstract type through a path alias. */
    private String abstractIdentity(OwModule module, String member) {
        String implementation = module.typeAliases.get(member);
        if (implementation == null) {
            throw new RuntimeException("Unknown module type member " + module.name + "." + member);
        }
        if (implementation.contains(".")) {
            String[] parts = implementation.split("\\.", 2);
            Object supplied = module.captured.containsKey(parts[0])
                    ? module.captured.get(parts[0]) : globals.get(parts[0]);
            if (!(supplied instanceof OwModule dependent)) {
                throw new RuntimeException("Unbound module path " + implementation + " in " + module.name);
            }
            return abstractIdentity(dependent, parts[1]);
        }
        return module.identity + "." + member;
    }

    /** Manifest type representation, potentially exposed through a dependent path. */
    private String publicRepresentation(OwModule module, String member) {
        Ast.ModuleTypeDecl signature = moduleTypes.get(module.signature);
        if (signature.manifestTypes.containsKey(member)) {
            String manifest = signature.manifestTypes.get(member);
            if (!manifest.contains(".")) return manifest;
            String[] parts = manifest.split("\\.", 2);
            Object dependency = module.captured.containsKey(parts[0])
                    ? module.captured.get(parts[0]) : globals.get(parts[0]);
            if (!(dependency instanceof OwModule named)) {
                throw new RuntimeException("Unbound manifest type path " + manifest);
            }
            return publicRepresentation(named, parts[1]);
        }
        String implementation = module.typeAliases.get(member);
        if (implementation != null && implementation.contains(".")) {
            String[] parts = implementation.split("\\.", 2);
            Object supplied = module.captured.containsKey(parts[0])
                    ? module.captured.get(parts[0]) : globals.get(parts[0]);
            if (!(supplied instanceof OwModule dependent)) {
                throw new RuntimeException("Unbound module path " + implementation + " in " + module.name);
            }
            return publicRepresentation(dependent, parts[1]);
        }
        return null;
    }

    private Object invokeModuleExport(OwModule module, String name, List<Object> args) {
        Ast.ModuleTypeDecl signature = moduleTypes.get(module.signature);
        boolean exposed = false;
        for (Ast.MethodSig member : signature.methods) {
            if (member.name.equals(name)) { exposed = true; break; }
        }
        if (!exposed) {
            throw new RuntimeException("Module " + module.name + " does not export " + name +
                    " under signature " + signature.name);
        }
        Ast.MethodDecl method = module.definitions.get(name);
        if (method == null) {
            throw new RuntimeException("Module " + module.name + " lacks export " + name);
        }
        if (method.params.size() != args.size()) {
            throw new RuntimeException("Module " + module.name + "." + name +
                    " expects " + method.params.size() + " args, got " + args.size());
        }
        Map<String, Object> local = new HashMap<>(module.captured);
        for (int i = 0; i < method.params.size(); i++) {
            String paramType = method.paramTypes.get(i);
            Object value = args.get(i);
            if (paramType != null && module.typeAliases.containsKey(paramType)) {
                String representationType = publicRepresentation(module, paramType);
                if (representationType != null) {
                    checkType(representationType, value, "manifest type " + signature.name + "." + paramType);
                } else {
                    String expectedIdentity = abstractIdentity(module, paramType);
                    if (!(value instanceof OwOpaque opaque) ||
                            !opaque.typeIdentity.equals(expectedIdentity)) {
                        throw new RuntimeException("Abstract type mismatch in " +
                                module.name + "." + name + ": expected " + expectedIdentity);
                    }
                    // A functor's dependent type is opaque to the functor itself.
                    // Keep the token sealed when passing it to the captured module.
                    if (!module.typeAliases.get(paramType).contains(".")) {
                        value = opaque.representation;
                        checkType(module.typeAliases.get(paramType), value,
                                "representation of " + expectedIdentity);
                    }
                }
            } else if (paramType != null) {
                checkType(paramType, value, "argument " + (i + 1) +
                        " of " + module.name + "." + name);
            }
            local.put(method.params.get(i), value);
        }
        Object result = 0;
        try {
            execBlock(method.body, local);
        } catch (ReturnSignal signal) {
            result = signal.value;
        }
        if (method.returnType != null && module.typeAliases.containsKey(method.returnType)) {
            String representationType = publicRepresentation(module, method.returnType);
            if (representationType != null) {
                checkType(representationType, result, "manifest return type " +
                        signature.name + "." + method.returnType);
                return result;
            }
            String identity = abstractIdentity(module, method.returnType);
            if (result instanceof OwOpaque opaque) {
                if (!opaque.typeIdentity.equals(identity)) {
                    throw new RuntimeException("Abstract return type mismatch: expected " + identity);
                }
                return result;
            }
            // An opaque path alias cannot be fabricated by a functor.
            if (module.typeAliases.get(method.returnType).contains(".")) {
                throw new RuntimeException("Abstract return type mismatch: expected " + identity +
                        ", got a raw representation");
            }
            checkType(module.typeAliases.get(method.returnType), result,
                      "representation of " + identity);
            return new OwOpaque(identity, result);
        }
        if (method.returnType != null) {
            checkType(method.returnType, result, "return value of " + module.name + "." + name);
        }
        return result;
    }

    private Object invokeMethod(OwObject obj, String name, List<Object> args, boolean external) {
        Ast.MethodDecl m = findMethod(obj.cls, name);
        if (m == null && repositoryMetadata(obj.cls) != null)
            return invokeRepository(obj.cls, name, args);
        if (m == null) throw new RuntimeException("Class " + obj.cls.name + " has no method '" + name + "'");
        if (m.isPrivate && external) {
            throw new RuntimeException("Method '" + name + "' of " + obj.cls.name + " is private");
        }
        return invokeMethodDecl(obj, m, args);
    }

    private Object invokeMethodDecl(OwObject obj, Ast.MethodDecl m, List<Object> args) {
        if (m.annotations.contains("Transactional"))
            return invokeTransactionalMethod(obj, m, args);
        return invokeMethodBody(obj, m, args);
    }

    /** REQUIRED propagation: nested annotated methods join the outer transaction.
     * Any nested failure marks the outer transaction rollback-only, even when
     * the caller catches the exception and continues processing.
     */
    private Object invokeTransactionalMethod(OwObject obj, Ast.MethodDecl m, List<Object> args) {
        int depth = transactionalDepth.get();
        boolean owner = depth == 0;
        if (owner) {
            invokeTransactionExtension("night.data.begin");
            transactionRollbackOnly.set(false);
        }
        transactionalDepth.set(depth + 1);
        try {
            Object result = invokeMethodBody(obj, m, args);
            if (owner) {
                if (transactionRollbackOnly.get()) {
                    invokeTransactionExtension("night.data.rollback");
                    throw new IllegalStateException("Night transaction marked rollback-only");
                }
                invokeTransactionExtension("night.data.commit");
            }
            return result;
        } catch (RuntimeException | Error failure) {
            transactionRollbackOnly.set(true);
            if (owner) {
                try {
                    // A failed commit/rollback may already have released the
                    // connection. Preserve the original failure message.
                    invokeTransactionExtension("night.data.rollback");
                } catch (RuntimeException cleanup) {
                    failure.addSuppressed(cleanup);
                }
            }
            throw failure;
        } finally {
            if (owner) {
                transactionalDepth.remove();
                transactionRollbackOnly.remove();
            } else {
                transactionalDepth.set(depth);
            }
        }
    }

    private void invokeTransactionExtension(String operation) {
        RuntimeExtension matching = null;
        for (RuntimeExtension candidate : extensions) {
            if (!candidate.supports(operation)) continue;
            if (matching != null)
                throw new IllegalStateException("Ambiguous OW transaction extension: " + operation);
            matching = candidate;
        }
        if (matching == null)
            throw new IllegalStateException("@Transactional requires the Night JDBC runtime extension");
        Object result = matching.invoke(operation, List.of());
        if (!(result instanceof Number n) || n.intValue() != 1)
            throw new IllegalStateException("Night transaction operation unsuccessful: " + operation);
    }

    private Object invokeMethodBody(OwObject obj, Ast.MethodDecl m, List<Object> args) {
        if (m.params.size() != args.size()) {
            throw new RuntimeException("Method " + m.name + " expects "
                    + m.params.size() + " args, got " + args.size());
        }
        Map<String, Object> local = new HashMap<>();
        local.put("this", obj);
        for (int i = 0; i < m.params.size(); i++) {
            String parameterType = m.paramTypes.get(i);
            if (parameterType != null) {
                checkType(parameterType, args.get(i), "argument " + (i + 1) + " of " + m.name);
            }
            local.put(m.params.get(i), args.get(i));
        }
        Object result = 0;
        try {
            execBlock(m.body, local);
        } catch (ReturnSignal rs) {
            result = rs.value;
        }
        if (m.returnType != null) {
            checkType(m.returnType, result, "return value of " + m.name);
        }
        return result;
    }

    /** Module-local abstract type names are valid in the matching signature. */
    private void requireModuleType(String type, Ast.ModuleTypeDecl signature, String context) {
        if (signature != null && signature.abstractTypes.contains(type)) return;
        requireKnownType(type, context);
    }

    /** Ensure typed OW declarations only refer to known primitives or loaded types. */
    private void requireKnownType(String name, String context) {
        if (name == null) return;
        if (Set.of("int", "string", "str", "bool", "boolean", "array", "list", "float", "double")
                .contains(name)) return;
        if (classes.containsKey(name) || interfaces.containsKey(name) ||
                enums.containsKey(name) || moduleTypes.containsKey(name) ||
                functorTypes.containsKey(name)) return;
        throw new RuntimeException("Unknown type '" + name + "' in " + context);
    }

    /** Reject invalid interface implementations before evaluating the program.
     * OW's interface signatures currently specify method names and arity only;
     * parameter/return type matching is not yet part of the OW grammar.
     */
    private void validateInterfaceImplementations() {
        // Reject typos in signatures even if the method is never called.
        for (Ast.InterfaceDecl iface : interfaces.values()) {
            for (Ast.MethodSig method : iface.methods) {
                for (String type : method.paramTypes) requireKnownType(type, iface.name + "." + method.name);
                requireKnownType(method.returnType, iface.name + "." + method.name);
            }
        }
        for (Ast.ClassDecl cls : classes.values()) {
            for (Ast.MethodDecl method : cls.methods) {
                for (String type : method.paramTypes) requireKnownType(type, cls.name + "." + method.name);
                requireKnownType(method.returnType, cls.name + "." + method.name);
            }
        }
        Set<String> verified = new HashSet<>();
        for (Ast.ClassDecl cls : classes.values()) {
            checkInheritance(cls, new HashSet<>(), verified);
        }
        for (Ast.ClassDecl cls : classes.values()) {
            for (Ast.ClassDecl ancestor : classChain(cls)) {
                for (String superName : ancestor.supers) {
                    Ast.InterfaceDecl iface = interfaces.get(superName);
                    if (iface == null) continue;
                    Set<String> names = new HashSet<>();
                    for (Ast.MethodSig required : iface.methods) {
                        if (!names.add(required.name)) {
                            throw new RuntimeException("Interface " + iface.name +
                                    " declares duplicate method " + required.name);
                        }
                        Ast.MethodDecl provided = findMethod(cls, required.name);
                        if (provided == null) {
                            throw new RuntimeException("Class " + cls.name +
                                    " does not implement " + iface.name + "." + required.name +
                                    "/" + required.params.size());
                        }
                        if (provided.isPrivate) {
                            throw new RuntimeException("Class " + cls.name + "." +
                                    provided.name + " is private but required publicly by " + iface.name);
                        }
                        if (provided.params.size() != required.params.size()) {
                            throw new RuntimeException("Class " + cls.name + "." +
                                    required.name + " takes " + provided.params.size() +
                                    " argument(s), but " + iface.name + " requires " +
                                    required.params.size());
                        }
                        for (int a = 0; a < required.params.size(); a++) {
                            String expectedType = required.paramTypes.get(a);
                            if (expectedType != null && !expectedType.equals(provided.paramTypes.get(a))) {
                                throw new RuntimeException("Class " + cls.name + "." +
                                        required.name + " parameter " + (a + 1) +
                                        " must be " + expectedType + " for " + iface.name);
                            }
                        }
                        if (required.returnType != null &&
                                !required.returnType.equals(provided.returnType)) {
                            throw new RuntimeException("Class " + cls.name + "." +
                                    required.name + " must return " + required.returnType +
                                    " for " + iface.name);
                        }
                    }
                }
            }
        }
    }

    /** Detect invalid or cyclic class inheritance before walking class chains. */
    private void checkInheritance(Ast.ClassDecl cls, Set<String> visiting,
                                   Set<String> visited) {
        if (visited.contains(cls.name)) return;
        if (!visiting.add(cls.name)) {
            throw new RuntimeException("Cyclic class inheritance at " + cls.name);
        }
        for (String parentName : cls.supers) {
            Ast.ClassDecl parentClass = classes.get(parentName);
            if (parentClass != null) {
                checkInheritance(parentClass, visiting, visited);
            } else if (!interfaces.containsKey(parentName)) {
                throw new RuntimeException("Class " + cls.name +
                        " extends unknown class or interface " + parentName);
            }
        }
        visiting.remove(cls.name);
        visited.add(cls.name);
    }

    /** The class and its superclass chain (interfaces are skipped — they carry no state/behaviour). */
    private List<Ast.ClassDecl> classChain(Ast.ClassDecl cls) {
        List<Ast.ClassDecl> chain = new ArrayList<>();
        Deque<Ast.ClassDecl> stack = new ArrayDeque<>();
        stack.push(cls);
        while (!stack.isEmpty()) {
            Ast.ClassDecl c = stack.pop();
            chain.add(0, c); // base first
            for (String sup : c.supers) {
                Ast.ClassDecl pc = classes.get(sup);
                if (pc != null) stack.push(pc);
            }
        }
        // de-duplicate while keeping base-first order
        LinkedHashSet<Ast.ClassDecl> seen = new LinkedHashSet<>(chain);
        return new ArrayList<>(seen);
    }

    private Ast.MethodDecl findMethod(Ast.ClassDecl cls, String name) {
        // most-derived wins: search cls first, then up the parents
        Ast.ClassDecl c = cls;
        List<Ast.ClassDecl> order = new ArrayList<>(classChain(cls));
        Collections.reverse(order); // derived first
        for (Ast.ClassDecl cd : order) {
            for (Ast.MethodDecl m : cd.methods) {
                if (m.name.equals(name)) return m;
            }
        }
        return null;
    }

    private Ast.FieldDecl findField(Ast.ClassDecl cls, String name) {
        List<Ast.ClassDecl> order = new ArrayList<>(classChain(cls));
        Collections.reverse(order);
        for (Ast.ClassDecl cd : order) {
            for (Ast.FieldDecl f : cd.fields) {
                if (f.name.equals(name)) return f;
            }
        }
        return null;
    }

    private boolean classMatchesType(Ast.ClassDecl cls, String typeName) {
        for (Ast.ClassDecl c : classChain(cls)) {
            if (c.name.equals(typeName)) return true;
            for (String sup : c.supers) if (sup.equals(typeName)) return true;
        }
        return false;
    }

    // ---- built-in database ----

    private List<OwRecord> rowsOf(String model) {
        List<OwRecord> rows = db.get(model);
        if (rows == null) throw new RuntimeException("Unknown model: " + model);
        return rows;
    }

    private void saveRow(Ast.SaveStmt save, Map<String, Object> env) {
        if (!models.containsKey(save.model)) throw new RuntimeException("Unknown model: " + save.model);
        Object value = evalExpr(save.record, env);
        if (!(value instanceof Map)) {
            throw new RuntimeException("save " + save.model + ": expects a record like {field: value, ...}");
        }
        @SuppressWarnings("unchecked")
        Map<String, Object> src = (Map<String, Object>) value;
        OwRecord row = new OwRecord();
        row.putAll(src);

        // light type validation against the model's declared fields
        Ast.ModelDecl md = models.get(save.model);
        for (Ast.FieldDecl f : md.fields) {
            if (f.typeName != null && row.containsKey(f.name) && row.get(f.name) != null) {
                checkType(f.typeName, row.get(f.name), "field '" + f.name + "' of " + save.model);
            }
        }

        List<OwRecord> rows = rowsOf(save.model);
        if (row.containsKey("id")) {
            // upsert: replace an existing row with the same id, else append
            Object id = row.get("id");
            int at = -1;
            for (int i = 0; i < rows.size(); i++) {
                if (valuesEqual(rows.get(i).get("id"), id)) { at = i; break; }
            }
            if (at >= 0) rows.set(at, row); else rows.add(row);
        } else {
            row.put("id", nextId(rows));
            rows.add(row);
        }
        persist();
    }

    private int nextId(List<OwRecord> rows) {
        int max = 0;
        for (OwRecord r : rows) {
            Object id = r.get("id");
            if (id instanceof Integer i && i > max) max = i;
        }
        return max + 1;
    }

    private void deleteRows(Ast.DeleteStmt del, Map<String, Object> env) {
        List<OwRecord> rows = rowsOf(del.model);
        if (del.where == null) {
            rows.clear();
        } else {
            rows.removeIf(row -> truthy(evalExpr(del.where, rowEnv(row, env))));
        }
        persist();
    }

    private Object find(Ast.FindExpr fe, Map<String, Object> env) {
        List<OwRecord> rows = rowsOf(fe.model);
        List<Object> result = new ArrayList<>();
        for (OwRecord row : rows) {
            if (fe.where == null || truthy(evalExpr(fe.where, rowEnv(row, env)))) {
                result.add(row);
            }
        }
        return result;
    }

    /** Query evaluation scope: caller's locals, with the row's fields shadowing on top. */
    private Map<String, Object> rowEnv(OwRecord row, Map<String, Object> callerEnv) {
        Map<String, Object> e = new HashMap<>(callerEnv);
        e.putAll(row);
        return e;
    }

    private java.nio.file.Path dbPath() {
        String p = System.getProperty("ow.db.path");
        if (p == null) p = System.getenv("OW_DB_PATH");
        if (p == null) p = "ow-data.json";
        return java.nio.file.Path.of(p);
    }

    @SuppressWarnings("unchecked")
    private void loadDb() {
        if (dbLoaded) return;
        dbLoaded = true;
        java.nio.file.Path path = dbPath();
        if (!java.nio.file.Files.exists(path)) return;
        try {
            String text = java.nio.file.Files.readString(path, StandardCharsets.UTF_8);
            Object parsed = Json.parse(text);
            if (parsed instanceof Map<?, ?> top) {
                for (Map.Entry<?, ?> e : top.entrySet()) {
                    String model = String.valueOf(e.getKey());
                    if (!db.containsKey(model)) continue; // ignore models not declared this run
                    if (e.getValue() instanceof List<?> list) {
                        List<OwRecord> rows = db.get(model);
                        rows.clear();
                        for (Object o : list) if (o instanceof OwRecord r) rows.add(r);
                    }
                }
            }
        } catch (Exception ex) {
            out.println("[db] could not load " + path + ": " + ex.getMessage());
        }
    }

    private void persist() {
        OwRecord top = new OwRecord();
        for (Map.Entry<String, List<OwRecord>> e : db.entrySet()) {
            top.put(e.getKey(), new ArrayList<Object>(e.getValue()));
        }
        try {
            java.nio.file.Files.writeString(dbPath(), Json.write(top), StandardCharsets.UTF_8);
        } catch (Exception ex) {
            out.println("[db] could not save " + dbPath() + ": " + ex.getMessage());
        }
    }

    // ---- type checking for typed vars/fields ----

    private void checkType(String typeName, Object value, String what) {
        switch (typeName) {
            case "int" -> {
                if (!(value instanceof Integer) && !(value instanceof Boolean))
                    throw typeErr(typeName, value, what);
            }
            case "string", "str" -> {
                if (!(value instanceof String)) throw typeErr(typeName, value, what);
            }
            case "bool", "boolean" -> {
                if (!(value instanceof Boolean) && !(value instanceof Integer))
                    throw typeErr(typeName, value, what);
            }
            case "array", "list", "string_array", "mixed_array" -> {
                if (!(value instanceof List<?>)) throw typeErr(typeName, value, what);
            }
            case "int_map", "string_map", "mixed_map" -> {
                if (!(value instanceof OwRecord)) throw typeErr(typeName, value, what);
            }
            case "float", "double" -> {
                if (!(value instanceof Double) && !(value instanceof Integer))
                    throw typeErr(typeName, value, what);
            }
            default -> {
                if (enums.containsKey(typeName)) {
                    if (!(value instanceof OwEnumValue ev) || !ev.enumName.equals(typeName))
                        throw typeErr(typeName, value, what);
                } else if (classes.containsKey(typeName) || interfaces.containsKey(typeName)) {
                    if (!(value instanceof OwObject obj) || !classMatchesType(obj.cls, typeName))
                        throw typeErr(typeName, value, what);
                } else if (moduleTypes.containsKey(typeName)) {
                    if (!(value instanceof OwModule module) ||
                        !ModuleTypeChecker.matches(moduleTypes.get(module.signature), moduleTypes.get(typeName))) {
                        throw typeErr(typeName, value, what);
                    }
                } else if (functorTypes.containsKey(typeName)) {
                    if (!(value instanceof OwFunctor functor) ||
                        !ModuleTypeChecker.matchesFunctor(functor.declaration,
                                functorTypes.get(typeName), moduleTypes)) {
                        throw typeErr(typeName, value, what);
                    }
                } else {
                    throw new RuntimeException("Unknown type '" + typeName + "' in " + what);
                }
            }
        }
    }

    private RuntimeException typeErr(String typeName, Object value, String what) {
        return new RuntimeException("Type error: " + what + " expects " + typeName
                + " but got " + typeNameOf(value) + " (" + formatValue(value) + ")");
    }

    private String typeNameOf(Object v) {
        if (v instanceof OwFunctor f) return "functor " + f.declaration.name;
        if (v instanceof OwOpaque o) return "abstract " + o.typeIdentity;
        if (v instanceof OwModule m) return m.signature;
        if (v instanceof Integer) return "int";
        if (v instanceof String) return "string";
        if (v instanceof Boolean) return "bool";
        if (v instanceof List<?>) return "array";
        if (v instanceof OwEnumValue ev) return ev.enumName;
        if (v instanceof OwObject o) return o.cls.name;
        return String.valueOf(v == null ? "null" : v.getClass().getSimpleName());
    }

    // ---- builtins ----

    private static final Set<String> BUILTINS = new HashSet<>(Arrays.asList(
            "input", "int", "len", "array", "str", "mod", "rand", "time_ms",
            "secure_rand", "yaml_load", "yaml_parse", "value_kind",
            "json", "json_parse", "param", "query", "body", "body_json", "response",
            "ui_text", "ui_heading", "ui_button", "ui_row", "ui_col",
            "ui_grid", "ui_disc", "ui_image", "ui_input",
            "ui_bar", "ui_space", "ui_card", "ui_backdrop",
            "ui_run", "ui_run_web", "ui_run_native", "ui_stop",
            "audio_play", "audio_music", "audio_stop", "mic_level", "mic_transcribe",
            "save", "load", "exists",
            "upper", "lower", "trim", "substr", "index_of", "contains",
            "replace", "split", "char_at",
            "abs", "min", "max", "pow", "sqrt", "clamp",
            "floor", "round", "ceil",
            "sleep", "now_ms",
            "map_get", "map_has", "map_set", "map_delete",
            "map_keys", "map_values", "map_size",
            "pack", "unpack", "module_scan",
            "component_scan", "component_get", "component_mount",
            "assert", "extension", "native_is", "native_cast"
    ));

    private static boolean isBuiltin(String name) { return BUILTINS.contains(name); }

    /** Dictionary keys are always strings; reject other key types with a clear error. */
    private String mapKey(Object key) {
        if (key instanceof String s) return s;
        throw new RuntimeException("Dictionary keys must be strings, got " + formatValue(key));
    }

    /** Require a dictionary value, used by the map_* builtins. */
    private OwRecord asRecord(Object value, String fn) {
        if (value instanceof OwRecord rec) return rec;
        throw new RuntimeException(fn + " expects a dictionary as its first argument, got " + formatValue(value));
    }

    private Object evalBuiltin(Ast.CallExpr call, Map<String, Object> env) {
        return switch (call.name) {
            case "input" -> builtinInput(call, env);
            case "int" -> builtinInt(call, env);
            case "str" -> formatValue(evalExpr(arg(call, 0, 1), env));
            case "len" -> builtinLen(call, env);
            case "array" -> builtinArray(call, env);
            case "mod" -> builtinMod(call, env);
            case "rand" -> builtinRand(call, env);
            case "secure_rand" -> {
                requireArgCount(call, 1);
                Object value = evalExpr(call.args.get(0), env);
                if (!(value instanceof Integer n) || n <= 0)
                    throw new IllegalArgumentException("secure_rand expects a positive integer");
                yield secureRandom.nextInt(n);
            }
            case "yaml_load" -> {
                requireArgCount(call, 1);
                yield SystemYaml.load(mediaFile(str(call, 0, env)).toPath());
            }
            case "value_kind" -> {
                requireArgCount(call, 1);
                Object v = evalExpr(call.args.get(0), env);
                yield v instanceof Integer ? "int" : v instanceof String ? "string" :
                    v instanceof List ? "array" : v instanceof Map ? "map" :
                    v instanceof Boolean ? "bool" : v instanceof Double ? "float" : "other";
            }
            case "yaml_parse" -> {
                requireArgCount(call, 1);
                yield SystemYaml.parse(str(call, 0, env));
            }
            case "time_ms" -> { requireArgCount(call, 0); yield (int) (System.currentTimeMillis() % 1000000000L); }
            case "json" -> { requireArgCount(call, 1); yield Json.write(evalExpr(call.args.get(0), env)); }
            case "json_parse" -> { requireArgCount(call, 1); yield Json.parse(formatValue(evalExpr(call.args.get(0), env))); }
            case "param" -> reqSub("params", str(call, 0, env));
            case "query" -> reqSub("query", str(call, 0, env));
            case "body" -> { requireArgCount(call, 0); yield reqField("body"); }
            case "body_json" -> { requireArgCount(call, 0); yield Json.parse(String.valueOf(reqField("body"))); }
            case "response" -> { requireArgCount(call, 2); yield new OwResponse(
                    toInt(evalExpr(call.args.get(0), env)), evalExpr(call.args.get(1), env)); }
            case "ui_text" -> builtinUiLabel("text", call, env);
            case "ui_heading" -> builtinUiLabel("heading", call, env);
            case "ui_button" -> builtinUiButton(call, env);
            case "ui_row" -> uiContainer("row", call, env);
            case "ui_col" -> uiContainer("col", call, env);
            case "ui_grid" -> builtinUiGrid(call, env);
            case "ui_disc" -> uiNode("disc", "color", str(call, 0, env));
            case "ui_image" -> builtinUiImage(call, env);
            case "ui_input" -> builtinUiInput(call, env);
            case "ui_bar" -> builtinUiBar(call, env);
            case "ui_space" -> builtinUiSpace(call, env);
            case "ui_card" -> builtinUiCard(call, env);
            case "ui_backdrop" -> builtinUiBackdrop(call, env);
            case "ui_run" -> builtinUiRun(call, env, null);
            case "ui_run_web" -> builtinUiRun(call, env, "web");
            case "ui_run_native" -> builtinUiRun(call, env, "native");
            case "ui_stop" -> { if (ui != null) ui.requestStop(); yield 0; }
            case "audio_play" -> builtinAudioPlay(call, env);
            case "audio_music" -> builtinAudioMusic(call, env);
            case "audio_stop" -> builtinAudioStop(call);
            case "mic_level" -> builtinMicLevel(call, env);
            case "mic_transcribe" -> builtinMicTranscribe(call, env);
            case "save" -> builtinSave(call, env);
            case "load" -> builtinLoad(call, env);
            case "exists" -> builtinExists(call, env);
            case "upper" -> { requireArgCount(call, 1); yield str(call, 0, env).toUpperCase(); }
            case "lower" -> { requireArgCount(call, 1); yield str(call, 0, env).toLowerCase(); }
            case "trim" -> { requireArgCount(call, 1); yield str(call, 0, env).trim(); }
            case "substr" -> builtinSubstr(call, env);
            case "index_of" -> { requireArgCount(call, 2); yield str(call, 0, env).indexOf(str(call, 1, env)); }
            case "contains" -> { requireArgCount(call, 2); yield str(call, 0, env).contains(str(call, 1, env)) ? 1 : 0; }
            case "replace" -> { requireArgCount(call, 3); yield str(call, 0, env).replace(str(call, 1, env), str(call, 2, env)); }
            case "split" -> builtinSplit(call, env);
            case "char_at" -> builtinCharAt(call, env);
            case "abs" -> { requireArgCount(call, 1); int n = toInt(evalExpr(call.args.get(0), env)); yield n < 0 ? -n : n; }
            case "min" -> { requireArgCount(call, 2); int a = toInt(evalExpr(call.args.get(0), env)); int b = toInt(evalExpr(call.args.get(1), env)); yield a < b ? a : b; }
            case "max" -> { requireArgCount(call, 2); int a = toInt(evalExpr(call.args.get(0), env)); int b = toInt(evalExpr(call.args.get(1), env)); yield a > b ? a : b; }
            case "pow" -> builtinPow(call, env);
            case "sqrt" -> builtinSqrt(call, env);
            case "clamp" -> builtinClamp(call, env);
            case "floor" -> { requireArgCount(call, 1); yield (int) Math.floor(toDouble(evalExpr(call.args.get(0), env))); }
            case "ceil" -> { requireArgCount(call, 1); yield (int) Math.ceil(toDouble(evalExpr(call.args.get(0), env))); }
            case "round" -> { requireArgCount(call, 1); yield (int) Math.round(toDouble(evalExpr(call.args.get(0), env))); }
            case "sleep" -> builtinSleep(call, env);
            case "now_ms" -> { requireArgCount(call, 0); yield (int) (System.currentTimeMillis() - startMillis); }
            case "map_get" -> {
                requireArgCount(call, 3);
                OwRecord m = asRecord(evalExpr(call.args.get(0), env), "map_get");
                String k = mapKey(evalExpr(call.args.get(1), env));
                // Fallback is only evaluated when the key is absent (lazy), and a
                // present key wins even when its stored value is 0/false/""/null.
                yield m.containsKey(k) ? m.get(k) : evalExpr(call.args.get(2), env);
            }
            case "map_has" -> {
                requireArgCount(call, 2);
                OwRecord m = asRecord(evalExpr(call.args.get(0), env), "map_has");
                yield m.containsKey(mapKey(evalExpr(call.args.get(1), env)));
            }
            case "map_set" -> {
                requireArgCount(call, 3);
                OwRecord m = asRecord(evalExpr(call.args.get(0), env), "map_set");
                m.put(mapKey(evalExpr(call.args.get(1), env)), evalExpr(call.args.get(2), env));
                yield m;
            }
            case "map_delete" -> {
                requireArgCount(call, 2);
                OwRecord m = asRecord(evalExpr(call.args.get(0), env), "map_delete");
                m.remove(mapKey(evalExpr(call.args.get(1), env)));
                yield m;
            }
            case "map_keys" -> {
                requireArgCount(call, 1);
                OwRecord m = asRecord(evalExpr(call.args.get(0), env), "map_keys");
                yield new ArrayList<Object>(m.keySet());
            }
            case "map_values" -> {
                requireArgCount(call, 1);
                OwRecord m = asRecord(evalExpr(call.args.get(0), env), "map_values");
                yield new ArrayList<Object>(m.values());
            }
            case "map_size" -> {
                requireArgCount(call, 1);
                yield asRecord(evalExpr(call.args.get(0), env), "map_size").size();
            }
            case "pack" -> builtinPack(call, env);
            case "module_scan" -> builtinModuleScan(call, env);
            case "component_scan" -> builtinComponentScan(call, env);
            case "component_get" -> builtinComponentGet(call, env);
            case "component_mount" -> builtinComponentMount(call, env);
            case "unpack" -> builtinUnpack(call, env);
            case "native_is", "native_cast" -> {
                requireArgCount(call, 2);
                Object value = evalExpr(call.args.get(0), env);
                if (!(value instanceof OwObject obj) || !obj.cls.annotations.contains("Native")
                        || !(call.args.get(1) instanceof Ast.StringLit target))
                    throw new RuntimeException(call.name + " requires a native object and literal type name");
                Ast.ClassDecl targetClass = classes.get(target.value);
                if ((targetClass == null || !targetClass.annotations.contains("Native"))
                        && !interfaces.containsKey(target.value))
                    throw new RuntimeException("Unknown native type " + target.value);
                boolean matches = classMatchesType(obj.cls, target.value);
                if (call.name.equals("native_is")) yield matches ? 1 : 0;
                if (!matches) throw new RuntimeException("Invalid native cast to " + target.value);
                yield obj;
            }
            case "assert" -> builtinAssert(call, env);
            case "extension" -> invokeExtension(call, env);
            default -> throw new RuntimeException("Unknown builtin: " + call.name);
        };
    }


    /**
     * Returns the publicly reachable native OW modules in the loaded program
     * whose signatures structurally satisfy the requested module_type.
     *
     * This is runtime *module* discovery, not an unrestricted filesystem scan.
     * Imported declarations, qualified namespaces and main-scope functor
     * instances can be discovered. Aliases of the same module value appear
     * only once. Private lexical children are never traversed.
     */
    private Object builtinModuleScan(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 1);
        Object requested = evalExpr(call.args.get(0), env);
        if (!(requested instanceof String name) || name.isBlank())
            throw new RuntimeException("module_scan expects a nonempty module_type name");
        Ast.ModuleTypeDecl contract = moduleTypes.get(name);
        if (contract == null)
            throw new RuntimeException("Unknown module type " + name);
        List<Object> results = new ArrayList<>();
        Set<OwModule> seen = Collections.newSetFromMap(new IdentityHashMap<>());
        // HashMap iteration is not stable: sort public global names for
        // deterministic component ordering across JVMs and test runs.
        for (Object value : new TreeMap<>(globals).values())
            collectPublicModules(value, contract, seen, results);
        return results;
    }

    private void collectPublicModules(Object value, Ast.ModuleTypeDecl contract,
                                      Set<OwModule> seen, List<Object> results) {
        if (value instanceof OwNamespace namespace) {
            for (Object child : new TreeMap<>(namespace.members).values())
                collectPublicModules(child, contract, seen, results);
            return;
        }
        if (!(value instanceof OwModule module) || !seen.add(module))
            return;
        Ast.ModuleTypeDecl actual = moduleTypes.get(module.signature);
        if (actual == null) return;
        if (ModuleTypeChecker.matches(actual, contract))
            results.add(module);
        // Never enumerate private lexical children. Only the public module
        // exports listed in the resolved signature may be reflected.
        for (String publicChild : new TreeSet<>(actual.nestedModules.keySet())) {
            OwModule child = module.children.get(publicChild);
            if (child != null)
                collectPublicModules(child, contract, seen, results);
        }
    }

    /** Component annotations describe OW classes, never Java reflection types. */
    private boolean isComponent(Ast.ClassDecl cls) {
        return cls.annotations.contains("Service") || cls.annotations.contains("Controller") ||
                repositoryMetadata(cls) != null;
    }

    private static String repositoryMetadata(Ast.ClassDecl cls) {
        for (String annotation : cls.annotations)
            if (annotation.startsWith("Repository:")) return annotation.substring("Repository:".length());
        return null;
    }

    /**
     * Repository operations are OW-native method dispatch, not generated
     * Java sources or reflection. Database adapter is supplied by Night's
     * RuntimeExtension and participates in the current JDBC transaction.
     */
    private Object invokeRepository(Ast.ClassDecl cls, String method, List<Object> args) {
        String[] mapping = repositoryMetadata(cls).split(":", -1);
        if (mapping.length != 2)
            throw new IllegalStateException("Invalid @Repository metadata for " + cls.name);
        int expected = switch (method) {
            case "save", "findById", "existsById", "deleteById" -> 1;
            case "updateById" -> 2;
            case "findAll" -> 0;
            case "page" -> 3;
            default -> throw new RuntimeException("Unknown repository operation: " + method);
        };
        if (args.size() != expected)
            throw new RuntimeException("Repository." + method + " expects " + expected + " argument(s)");
        String operation = "night.data.repo." + method;
        RuntimeExtension target = null;
        for (RuntimeExtension candidate : extensions) {
            if (!candidate.supports(operation)) continue;
            if (target != null)
                throw new IllegalStateException("Ambiguous Night repository extension");
            target = candidate;
        }
        if (target == null)
            throw new IllegalStateException("@Repository requires Night's JDBC platform extension");
        List<Object> parameters = new ArrayList<>();
        parameters.add(mapping[0]);
        parameters.add(mapping[1]);
        parameters.addAll(args);
        return target.invoke(operation, parameters);
    }

    /**
     * Validate injection edges before executing main and before constructing
     * any component. Only exact concrete annotated classes are eligible.
     */
    private void validateComponentGraph() {
        Map<String, List<String>> dependencies = new TreeMap<>();
        for (Ast.ClassDecl cls : classes.values()) {
            if (!isComponent(cls)) {
                for (Ast.FieldDecl field : cls.fields)
                    if (field.injected)
                        throw new RuntimeException("@Inject requires an OW component: " + cls.name);
                continue;
            }
            if (cls.annotations.size() != 1)
                throw new RuntimeException("OW component must have one stereotype: " + cls.name);
            if (repositoryMetadata(cls) != null && 
                    (!cls.methods.isEmpty() || !cls.fields.isEmpty() || !cls.supers.isEmpty()))
                throw new RuntimeException("@Repository may only declare generated CRUD methods: " + cls.name);
            List<String> edges = new ArrayList<>();
            for (Ast.ClassDecl owner : classChain(cls)) {
                for (Ast.FieldDecl field : owner.fields) {
                    if (!field.injected) continue;
                    Ast.ClassDecl provider = classes.get(field.typeName);
                    if (provider == null || !isComponent(provider))
                        throw new RuntimeException("Missing component " + field.typeName +
                                " required by " + cls.name + "." + field.name);
                    edges.add(field.typeName);
                }
            }
            dependencies.put(cls.name, edges);
        }
        // Validate route mapping contracts before main or any server starts.
        Set<String> routes = new HashSet<>();
        for (Ast.ClassDecl cls : classes.values()) {
            for (Ast.MethodDecl method : cls.methods) {
                for (String annotation : method.annotations) {
                    String spec = mappingSpec(annotation);
                    if (spec == null) continue;
                    if (!cls.annotations.contains("Controller"))
                        throw new RuntimeException("HTTP mapping requires @Controller: " + cls.name);
                    if (method.isPrivate || !method.params.isEmpty())
                        throw new RuntimeException("Mapped OW controller method must be public and argument-free: " +
                                cls.name + "." + method.name);
                    if (!routes.add(spec))
                        throw new RuntimeException("Duplicate annotated OW route: " + spec);
                }
            }
        }
        Set<String> finished = new HashSet<>();
        for (String name : dependencies.keySet())
            validateComponentVisit(name, dependencies, new LinkedHashSet<>(), finished);
    }

    private void validateComponentVisit(String name, Map<String, List<String>> graph,
                                        Set<String> active, Set<String> finished) {
        if (finished.contains(name)) return;
        if (!active.add(name))
            throw new RuntimeException("OW component dependency cycle: " + active + " -> " + name);
        for (String required : graph.getOrDefault(name, List.of()))
            validateComponentVisit(required, graph, active, finished);
        active.remove(name);
        finished.add(name);
    }

    private OwObject component(String name) {
        Ast.ClassDecl cls = classes.get(name);
        if (cls == null || !isComponent(cls))
            throw new RuntimeException("Unknown OW component: " + name);
        OwObject existing = componentInstances.get(name);
        if (existing != null) return existing;
        if (!constructingComponents.add(name))
            throw new RuntimeException("OW component construction cycle: " + name);
        try {
            Map<String, OwObject> injections = new LinkedHashMap<>();
            for (Ast.ClassDecl owner : classChain(cls))
                for (Ast.FieldDecl field : owner.fields)
                    if (field.injected)
                        injections.put(field.name, component(field.typeName));
            // Constructors are zero-argument. Injected fields become visible
            // after construction; do not rely on them inside new().
            OwObject instance = (OwObject) instantiate(
                    new Ast.NewExpr(name, List.of()), globals);
            for (Map.Entry<String, OwObject> injected : injections.entrySet())
                instance.fields.put(injected.getKey(), injected.getValue());
            componentInstances.put(name, instance);
            return instance;
        } finally {
            constructingComponents.remove(name);
        }
    }

    private Object builtinComponentScan(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 1);
        Object requested = evalExpr(call.args.get(0), env);
        if (!(requested instanceof String stereotype) ||
                !Set.of("Service", "Controller", "Repository", "All").contains(stereotype))
            throw new RuntimeException("component_scan requires Service, Controller, Repository or All");
        List<Object> found = new ArrayList<>();
        for (Ast.ClassDecl cls : new TreeMap<>(classes).values())
            if (isComponent(cls) &&
                    ("All".equals(stereotype) || cls.annotations.contains(stereotype) ||
                            ("Repository".equals(stereotype) && repositoryMetadata(cls) != null)))
                found.add(component(cls.name));
        return found;
    }

    private Object builtinComponentGet(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 1);
        Object requested = evalExpr(call.args.get(0), env);
        if (!(requested instanceof String name) || name.isBlank())
            throw new RuntimeException("component_get requires an annotated OW class name");
        return component(name);
    }

    /** Values are already parsed and validated by OW's parser. */
    private static String mappingSpec(String annotation) {
        if (annotation.startsWith("GetMapping:")) return "GET " + annotation.substring(11);
        if (annotation.startsWith("PostMapping:")) return "POST " + annotation.substring(12);
        return null;
    }

    /**
     * Mount a fully imported OW controller without a manual mount() method.
     * Legacy controllers still use mount(); mapped and manual styles cannot
     * be mixed for one controller, preventing duplicate routes.
     */
    private Object builtinComponentMount(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 1);
        Object candidate = evalExpr(call.args.get(0), env);
        if (!(candidate instanceof OwObject controller) ||
                !controller.cls.annotations.contains("Controller"))
            throw new IllegalArgumentException("component_mount requires an @Controller instance");
        List<Ast.MethodDecl> mapped = new ArrayList<>();
        for (Ast.MethodDecl method : controller.cls.methods)
            if (method.annotations.stream().anyMatch(a -> mappingSpec(a) != null))
                mapped.add(method);
        if (mapped.isEmpty())
            return invokeMethod(controller, "mount", List.of(), true);
        if (findMethod(controller.cls, "mount") != null)
            throw new IllegalStateException("Controller cannot mix HTTP mapping annotations and mount(): " +
                    controller.cls.name);
        if (web == null) web = new WebRuntime(this, out);
        // The same OW AST/dispatch is used for annotated and explicit routes,
        // keeping auth interceptors, request context, and response handling.
        for (Ast.MethodDecl method : mapped) {
            String spec = null;
            for (String annotation : method.annotations) {
                String found = mappingSpec(annotation);
                if (found != null) spec = found;
            }
            Ast.Expr target = new Ast.CallExpr("component_get",
                    List.of(new Ast.StringLit(controller.cls.name)));
            Ast.Expr invoke = new Ast.MethodCall(target, method.name, List.of());
            web.register(spec, List.of(new Ast.RespondStmt(invoke)));
        }
        return mapped.size();
    }

    private Object builtinPack(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 2);
        Object source = evalExpr(call.args.get(0), env);
        Object requested = evalExpr(call.args.get(1), env);
        if (!(requested instanceof String target))
            throw new RuntimeException("pack expects a module signature name string");
        Ast.ModuleTypeDecl required = moduleTypes.get(target);
        if (required == null) throw new RuntimeException("Unknown module type " + target);
        if (!(source instanceof OwModule module) ||
                !ModuleTypeChecker.matches(moduleTypes.get(module.signature), required)) {
            throw new RuntimeException("pack requires module matching " + target);
        }
        return new OwPackedModule(module, target);
    }

    private Object builtinUnpack(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 2);
        Object source = evalExpr(call.args.get(0), env);
        Object requested = evalExpr(call.args.get(1), env);
        if (!(requested instanceof String target))
            throw new RuntimeException("unpack expects a module signature name string");
        Ast.ModuleTypeDecl required = moduleTypes.get(target);
        if (required == null) throw new RuntimeException("Unknown module type " + target);
        if (!(source instanceof OwPackedModule packed))
            throw new RuntimeException("unpack expects a packed module value");
        if (!ModuleTypeChecker.matches(moduleTypes.get(packed.exposedSignature), required))
            throw new RuntimeException("unpack cannot widen a sealed module from " +
                    packed.exposedSignature + " to " + target);
        OwModule original = packed.original;
        OwModule view = new OwModule(original.name, target,
                new ArrayList<>(original.definitions.values()),
                original.captured, original.typeAliases, original.identity);
        view.children.putAll(original.children);
        return view;
    }

    private Ast.Expr arg(Ast.CallExpr call, int i, int expected) {
        if (call.args.size() != expected) {
            throw new RuntimeException(call.name + " expects " + expected + " args, got " + call.args.size());
        }
        return call.args.get(i);
    }

    private String str(Ast.CallExpr call, int i, Map<String, Object> env) {
        return formatValue(evalExpr(call.args.get(i), env));
    }

    private Object builtinInput(Ast.CallExpr call, Map<String, Object> env) {
        if (call.args.size() > 1) throw new RuntimeException("input expects 0 or 1 args");
        String prompt = "";
        if (call.args.size() == 1) prompt = formatValue(evalExpr(call.args.get(0), env));
        return inputProvider.readLine(prompt);
    }

    private Object builtinInt(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 1);
        Object value = evalExpr(call.args.get(0), env);
        if (value instanceof Integer i) return i;
        if (value instanceof Double d) return (int) (double) d; // truncate toward zero
        if (value instanceof Boolean b) return b ? 1 : 0;
        if (value instanceof String s) {
            try { return Integer.parseInt(s.trim()); }
            catch (NumberFormatException ex) {
                try { return (int) Double.parseDouble(s.trim()); }
                catch (NumberFormatException ex2) { throw new RuntimeException("Cannot convert to int: " + s); }
            }
        }
        throw new RuntimeException("int(...) expects a number, boolean, or string");
    }

    private Object builtinLen(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 1);
        Object value = evalExpr(call.args.get(0), env);
        if (value instanceof List<?> list) return list.size();
        if (value instanceof String s) return s.length();
        throw new RuntimeException("len(...) expects an array or string");
    }

    private Object builtinArray(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 2);
        int size = toIndex(evalExpr(call.args.get(0), env));
        Object fill = evalExpr(call.args.get(1), env);
        List<Object> list = new ArrayList<>(size);
        for (int i = 0; i < size; i++) list.add(cloneValue(fill));
        return list;
    }

    private Object reqField(String name) {
        OwRecord req = currentRequest.get();
        if (req == null) throw new RuntimeException("request builtins can only be used inside a route handler");
        return req.get(name);
    }

    private Object reqSub(String section, String key) {
        OwRecord req = currentRequest.get();
        if (req == null) throw new RuntimeException("request builtins can only be used inside a route handler");
        Object sub = req.get(section);
        return (sub instanceof OwRecord r) ? r.get(key) : null;
    }

    private Object builtinRand(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 1);
        int n = toInt(evalExpr(call.args.get(0), env));
        if (n <= 0) throw new RuntimeException("rand(n) expects n > 0");
        return random.nextInt(n);
    }

    private Object builtinMod(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 2);
        int a = toInt(evalExpr(call.args.get(0), env));
        int b = toInt(evalExpr(call.args.get(1), env));
        if (b == 0) throw new RuntimeException("mod by zero");
        return a % b;
    }

    // ---- file persistence builtins (JSON on disk) ----

    // save(path, value): write `value` to `path` as JSON. Creates parent
    // directories as needed. Returns 0.
    private Object builtinSave(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 2);
        File file = mediaFile(str(call, 0, env));
        Object value = evalExpr(call.args.get(1), env);
        try {
            File parent = file.getParentFile();
            if (parent != null) Files.createDirectories(parent.toPath());
            Files.writeString(file.toPath(), Json.write(value));
        } catch (IOException e) {
            throw new RuntimeException("save: cannot write '" + file + "': " + e.getMessage());
        }
        return 0;
    }

    // load(path): read `path` and return the parsed JSON value. Returns 0
    // when the file does not exist (use exists(path) to distinguish).
    private Object builtinLoad(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 1);
        File file = mediaFile(str(call, 0, env));
        if (!file.isFile()) return 0;
        try {
            return Json.parse(Files.readString(file.toPath()));
        } catch (IOException e) {
            throw new RuntimeException("load: cannot read '" + file + "': " + e.getMessage());
        }
    }

    // exists(path): 1 if the file exists, 0 otherwise.
    private Object builtinExists(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 1);
        return mediaFile(str(call, 0, env)).isFile() ? 1 : 0;
    }

    // ---- string builtins ----

    // substr(s, start, len): substring with clamped, exception-free bounds.
    private Object builtinSubstr(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 3);
        String s = str(call, 0, env);
        int start = toInt(evalExpr(call.args.get(1), env));
        int len = toInt(evalExpr(call.args.get(2), env));
        if (start < 0) start = 0;
        if (start > s.length()) start = s.length();
        if (len < 0) len = 0;
        int end = start + len;
        if (end > s.length()) end = s.length();
        return s.substring(start, end);
    }

    // split(s, sep): split on a literal separator into an array of strings.
    // Empty separator splits into individual characters. Empty fields are kept.
    private Object builtinSplit(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 2);
        String s = str(call, 0, env);
        String sep = str(call, 1, env);
        List<Object> out = new ArrayList<>();
        if (sep.isEmpty()) {
            for (int i = 0; i < s.length(); i++) out.add(String.valueOf(s.charAt(i)));
            return out;
        }
        int i = 0;
        while (true) {
            int j = s.indexOf(sep, i);
            if (j < 0) { out.add(s.substring(i)); break; }
            out.add(s.substring(i, j));
            i = j + sep.length();
        }
        return out;
    }

    // char_at(s, i): the character at index i as a 1-char string, "" if out of range.
    private Object builtinCharAt(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 2);
        String s = str(call, 0, env);
        int i = toInt(evalExpr(call.args.get(1), env));
        if (i < 0 || i >= s.length()) return "";
        return String.valueOf(s.charAt(i));
    }

    // ---- math builtins (integer semantics) ----

    // pow(base, exp): integer base^exp for exp >= 0.
    private Object builtinPow(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 2);
        int base = toInt(evalExpr(call.args.get(0), env));
        int exp = toInt(evalExpr(call.args.get(1), env));
        if (exp < 0) throw new RuntimeException("pow(base, exp) expects exp >= 0");
        int r = 1;
        for (int i = 0; i < exp; i++) r = r * base;
        return r;
    }

    // sqrt(n): integer floor square root (largest r with r*r <= n), n >= 0.
    private Object builtinSqrt(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 1);
        int n = toInt(evalExpr(call.args.get(0), env));
        if (n < 0) throw new RuntimeException("sqrt(n) expects n >= 0");
        int r = 0;
        while ((r + 1) * (r + 1) <= n) r++;
        return r;
    }

    // clamp(n, lo, hi): n constrained to [lo, hi].
    private Object builtinClamp(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 3);
        int n = toInt(evalExpr(call.args.get(0), env));
        int lo = toInt(evalExpr(call.args.get(1), env));
        int hi = toInt(evalExpr(call.args.get(2), env));
        if (lo > hi) throw new RuntimeException("clamp(n, lo, hi) expects lo <= hi");
        if (n < lo) return lo;
        if (n > hi) return hi;
        return n;
    }

    // ---- timing builtins ----

    /** Wall-clock millis at interpreter start; now_ms() counts from here. */
    private final long startMillis = System.currentTimeMillis();

    // sleep(ms): block for ms milliseconds (ms <= 0 is a no-op). Returns 0.
    private Object builtinSleep(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 1);
        int ms = toInt(evalExpr(call.args.get(0), env));
        if (ms > 0) {
            try {
                Thread.sleep(ms);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                throw new RuntimeException("sleep interrupted");
            }
        }
        return 0;
    }

    // assert(cond) / assert(cond, message): pass (return 0) when cond is
    // truthy; otherwise print "Assertion failed[: message]" to stderr and
    // exit with a non-zero status so test runners/CI see the failure.
    private Object builtinAssert(Ast.CallExpr call, Map<String, Object> env) {
        if (call.args.isEmpty() || call.args.size() > 2) {
            throw new RuntimeException("assert expects (cond) or (cond, message)");
        }
        if (truthy(evalExpr(call.args.get(0), env))) return 0;
        String message = call.args.size() == 2 ? str(call, 1, env) : "";
        throw new RuntimeException(message.isEmpty() ? "Assertion failed" : "Assertion failed: " + message);
    }

    // ---- audio & microphone builtins (pure JDK javax.sound.sampled) ----

    /** Background music clip, looped until audio_stop() or replaced. */
    private Clip musicClip;

    /** Resolve a possibly-relative media path against the process working dir. */
    private File mediaFile(String path) {
        File f = new File(path);
        return f.isAbsolute() ? f : new File(System.getProperty("user.dir"), path);
    }

    private Clip openClip(String path) {
        try {
            AudioInputStream in = AudioSystem.getAudioInputStream(mediaFile(path));
            Clip clip = AudioSystem.getClip();
            clip.open(in);
            return clip;
        } catch (Exception e) {
            throw new RuntimeException("audio: cannot open '" + path + "': " + e.getMessage());
        }
    }

    // audio_play(path): play a sound once (fire-and-forget), freeing it when done.
    private Object builtinAudioPlay(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 1);
        Clip clip = openClip(str(call, 0, env));
        clip.addLineListener(ev -> { if (ev.getType() == LineEvent.Type.STOP) ev.getLine().close(); });
        clip.start();
        return 0;
    }

    // audio_music(path): loop as background music, replacing any current track.
    private Object builtinAudioMusic(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 1);
        stopMusic();
        Clip clip = openClip(str(call, 0, env));
        clip.loop(Clip.LOOP_CONTINUOUSLY);
        musicClip = clip;
        return 0;
    }

    // audio_stop(): stop the background music started by audio_music.
    private Object builtinAudioStop(Ast.CallExpr call) {
        requireArgCount(call, 0);
        stopMusic();
        return 0;
    }

    private void stopMusic() {
        if (musicClip != null) {
            musicClip.stop();
            musicClip.close();
            musicClip = null;
        }
    }

    // mic_level(ms): record from the default microphone for `ms` milliseconds and
    // return the peak amplitude as an int 0..100. This is a raw loudness reading
    // (enough for a "speak to continue" mechanic); it is NOT speech recognition —
    // turning audio into words needs an external engine (see docs).
    private Object builtinMicLevel(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 1);
        int ms = toInt(evalExpr(call.args.get(0), env));
        if (ms <= 0) throw new RuntimeException("mic_level(ms) expects ms > 0");
        AudioFormat format = new AudioFormat(16000f, 16, 1, true, false); // 16kHz mono PCM, little-endian
        DataLine.Info info = new DataLine.Info(TargetDataLine.class, format);
        if (!AudioSystem.isLineSupported(info)) {
            throw new RuntimeException("mic_level: no microphone line available");
        }
        TargetDataLine line = null;
        try {
            line = (TargetDataLine) AudioSystem.getLine(info);
            line.open(format);
            line.start();
            byte[] buf = new byte[4096];
            long deadline = System.currentTimeMillis() + ms;
            int peak = 0;
            while (System.currentTimeMillis() < deadline) {
                int n = line.read(buf, 0, buf.length);
                for (int i = 0; i + 1 < n; i += 2) {
                    int sample = (short) ((buf[i] & 0xFF) | (buf[i + 1] << 8));
                    int amp = Math.abs(sample);
                    if (amp > peak) peak = amp;
                }
            }
            return (int) Math.round(peak * 100.0 / 32767.0);
        } catch (RuntimeException e) {
            throw e;
        } catch (Exception e) {
            throw new RuntimeException("mic_level: " + e.getMessage());
        } finally {
            if (line != null) { line.stop(); line.close(); }
        }
    }

    /** Cache of loaded Vosk models, keyed by model directory path. */
    private final Map<String, Model> voskModels = new HashMap<>();

    private Model voskModel(String modelPath) {
        return voskModels.computeIfAbsent(modelPath, p -> {
            File dir = mediaFile(p);
            if (!dir.isDirectory()) {
                throw new RuntimeException("mic_transcribe: model not found at '" + p
                        + "'. Download a Vosk model (https://alphacephei.com/vosk/models) and unzip it there.");
            }
            try {
                return new Model(dir.getAbsolutePath());
            } catch (Exception e) {
                throw new RuntimeException("mic_transcribe: failed to load model '" + p + "': " + e.getMessage());
            }
        });
    }

    // mic_transcribe(model_path, ms): record from the default microphone for `ms`
    // milliseconds and return the recognized speech as lowercased text, using the
    // offline Vosk model in the directory `model_path`. Returns "" if nothing is
    // recognized. Unlike mic_level (loudness), this turns speech into words.
    private Object builtinMicTranscribe(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 2);
        String modelPath = str(call, 0, env);
        int ms = toInt(evalExpr(call.args.get(1), env));
        if (ms <= 0) throw new RuntimeException("mic_transcribe(model, ms) expects ms > 0");
        Model model = voskModel(modelPath);
        AudioFormat format = new AudioFormat(16000f, 16, 1, true, false); // 16kHz mono PCM, little-endian
        DataLine.Info info = new DataLine.Info(TargetDataLine.class, format);
        if (!AudioSystem.isLineSupported(info)) {
            throw new RuntimeException("mic_transcribe: no microphone line available");
        }
        TargetDataLine line = null;
        try (Recognizer recognizer = new Recognizer(model, 16000f)) {
            line = (TargetDataLine) AudioSystem.getLine(info);
            line.open(format);
            line.start();
            byte[] buf = new byte[4096];
            long deadline = System.currentTimeMillis() + ms;
            while (System.currentTimeMillis() < deadline) {
                int n = line.read(buf, 0, buf.length);
                if (n > 0) recognizer.acceptWaveForm(buf, n);
            }
            Object parsed = Json.parse(recognizer.getFinalResult());
            String text = (parsed instanceof OwRecord r && r.get("text") != null)
                    ? String.valueOf(r.get("text")) : "";
            return text.trim().toLowerCase();
        } catch (RuntimeException e) {
            throw e;
        } catch (Exception e) {
            throw new RuntimeException("mic_transcribe: " + e.getMessage());
        } finally {
            if (line != null) { line.stop(); line.close(); }
        }
    }

    // ---- UI builtins → plain data nodes consumed by UiRuntime ----

    private Map<String, Object> uiNode(String type, String key, Object value) {
        Map<String, Object> node = new LinkedHashMap<>();
        node.put("type", type);
        node.put(key, value);
        return node;
    }

    @SuppressWarnings("unchecked")
    private Map<String, Object> uiContainer(String type, Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 1);
        Object children = evalExpr(call.args.get(0), env);
        if (!(children instanceof List<?>)) throw new RuntimeException(call.name + " expects an array of widgets");
        Map<String, Object> node = new LinkedHashMap<>();
        node.put("type", type);
        node.put("children", children);
        return node;
    }

    // ui_text / ui_heading, with an optional colour (name or #rrggbb).
    private Map<String, Object> builtinUiLabel(String type, Ast.CallExpr call, Map<String, Object> env) {
        if (call.args.size() < 1 || call.args.size() > 2) {
            throw new RuntimeException(call.name + " expects (text) or (text, color)");
        }
        Map<String, Object> node = new LinkedHashMap<>();
        node.put("type", type);
        node.put("text", str(call, 0, env));
        if (call.args.size() == 2) node.put("color", str(call, 1, env));
        return node;
    }

    // ui_image(src [, width, height]).
    private Map<String, Object> builtinUiImage(Ast.CallExpr call, Map<String, Object> env) {
        if (call.args.size() < 1 || call.args.size() > 3) {
            throw new RuntimeException("ui_image expects (src) or (src, width, height)");
        }
        Map<String, Object> node = new LinkedHashMap<>();
        node.put("type", "image");
        node.put("src", str(call, 0, env));
        if (call.args.size() >= 2) node.put("w", toInt(evalExpr(call.args.get(1), env)));
        if (call.args.size() == 3) node.put("h", toInt(evalExpr(call.args.get(2), env)));
        return node;
    }

    // ui_bar(value, max [, color]) — a progress/health bar.
    private Map<String, Object> builtinUiBar(Ast.CallExpr call, Map<String, Object> env) {
        if (call.args.size() < 2 || call.args.size() > 3) {
            throw new RuntimeException("ui_bar expects (value, max) or (value, max, color)");
        }
        Map<String, Object> node = new LinkedHashMap<>();
        node.put("type", "bar");
        node.put("value", toInt(evalExpr(call.args.get(0), env)));
        node.put("max", toInt(evalExpr(call.args.get(1), env)));
        if (call.args.size() == 3) node.put("color", str(call, 2, env));
        return node;
    }

    // ui_space([size]) — vertical spacing.
    private Map<String, Object> builtinUiSpace(Ast.CallExpr call, Map<String, Object> env) {
        if (call.args.size() > 1) throw new RuntimeException("ui_space expects () or (size)");
        int size = call.args.isEmpty() ? 8 : toInt(evalExpr(call.args.get(0), env));
        Map<String, Object> node = new LinkedHashMap<>();
        node.put("type", "space");
        node.put("size", size);
        return node;
    }

    // ui_card(children [, color]) — a rounded panel wrapping a list of widgets.
    @SuppressWarnings("unchecked")
    private Map<String, Object> builtinUiCard(Ast.CallExpr call, Map<String, Object> env) {
        if (call.args.size() < 1 || call.args.size() > 2) {
            throw new RuntimeException("ui_card expects (children) or (children, color)");
        }
        Object children = evalExpr(call.args.get(0), env);
        if (!(children instanceof List<?>)) throw new RuntimeException("ui_card expects an array of widgets");
        Map<String, Object> node = new LinkedHashMap<>();
        node.put("type", "card");
        node.put("children", children);
        if (call.args.size() == 2) node.put("color", str(call, 1, env));
        return node;
    }

    // ui_backdrop(src, child) — a full-window background image with a centered child.
    private Map<String, Object> builtinUiBackdrop(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 2);
        Map<String, Object> node = new LinkedHashMap<>();
        node.put("type", "backdrop");
        node.put("src", str(call, 0, env));
        node.put("child", evalExpr(call.args.get(1), env));
        return node;
    }

    private Map<String, Object> builtinUiGrid(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 2);
        int cols = toInt(evalExpr(call.args.get(0), env));
        Object children = evalExpr(call.args.get(1), env);
        if (!(children instanceof List<?>)) throw new RuntimeException("ui_grid expects (cols, array)");
        Map<String, Object> node = new LinkedHashMap<>();
        node.put("type", "grid");
        node.put("cols", cols);
        node.put("children", children);
        return node;
    }

    // ui_input(value, handler): a text field pre-filled with `value` that calls
    // `handler` with the current text (as a string) when the user submits it.
    private Map<String, Object> builtinUiInput(Ast.CallExpr call, Map<String, Object> env) {
        requireArgCount(call, 2);
        Map<String, Object> node = new LinkedHashMap<>();
        node.put("type", "input");
        node.put("value", formatValue(evalExpr(call.args.get(0), env)));
        node.put("onInput", formatValue(evalExpr(call.args.get(1), env)));
        return node;
    }

    private Map<String, Object> builtinUiButton(Ast.CallExpr call, Map<String, Object> env) {
        if (call.args.size() < 2 || call.args.size() > 3) {
            throw new RuntimeException("ui_button expects (label, handler) or (label, handler, arg)");
        }
        String label = formatValue(evalExpr(call.args.get(0), env));
        Object handler = evalExpr(call.args.get(1), env);
        Map<String, Object> node = new LinkedHashMap<>();
        node.put("type", "button");
        node.put("label", label);
        node.put("onClick", formatValue(handler));
        if (call.args.size() == 3) node.put("arg", evalExpr(call.args.get(2), env));
        return node;
    }

    private Object builtinUiRun(Ast.CallExpr call, Map<String, Object> env, String forcedMode) {
        if (call.args.size() < 1 || call.args.size() > 2) {
            throw new RuntimeException(call.name + " expects (renderFn) or (renderFn, title)");
        }
        String renderFn = formatValue(evalExpr(call.args.get(0), env));
        String title = call.args.size() == 2 ? formatValue(evalExpr(call.args.get(1), env)) : "Ow App";
        if (ui == null) {
            ui = resolveMode(forcedMode).equals("native")
                    ? new SwingUiRuntime(this, out)
                    : new UiRuntime(this, out);
        }
        ui.run(renderFn, title);
        return 0;
    }

    private static String resolveMode(String forced) {
        if (forced != null) return forced;
        String mode = System.getProperty("ow.ui.mode");
        if (mode == null) mode = System.getenv("OW_UI_MODE");
        return (mode != null && mode.equalsIgnoreCase("native")) ? "native" : "web";
    }

    private static void requireArgCount(Ast.CallExpr call, int expected) {
        if (call.args.size() != expected) {
            throw new RuntimeException("Function " + call.name + " expects "
                    + expected + " args, got " + call.args.size());
        }
    }

    // ---- value semantics ----

    private boolean valuesEqual(Object l, Object r) {
        if (l instanceof OwEnumValue || r instanceof OwEnumValue) return Objects.equals(l, r);
        if (l instanceof OwObject || r instanceof OwObject) return l == r;
        if (l instanceof List<?> || r instanceof List<?>) return Objects.equals(l, r);
        if (l instanceof String || r instanceof String) return formatValue(l).equals(formatValue(r));
        if (l instanceof Double || r instanceof Double) return toDouble(l) == toDouble(r);
        return toInt(l) == toInt(r);
    }

    private boolean compare(String op, Object l, Object r) {
        if (l instanceof OwEnumValue || r instanceof OwEnumValue) {
            return switch (op) {
                case "==" -> Objects.equals(l, r);
                case "!=" -> !Objects.equals(l, r);
                default -> throw new RuntimeException("Operator " + op + " not supported on enums");
            };
        }
        if (l instanceof OwObject || r instanceof OwObject) {
            return switch (op) {
                case "==" -> l == r;
                case "!=" -> l != r;
                default -> throw new RuntimeException("Operator " + op + " not supported on objects");
            };
        }
        if (l instanceof List<?> || r instanceof List<?>) {
            return switch (op) {
                case "==" -> Objects.equals(l, r);
                case "!=" -> !Objects.equals(l, r);
                default -> throw new RuntimeException("Operator " + op + " not supported on arrays");
            };
        }
        if (l instanceof String || r instanceof String) {
            String ls = formatValue(l);
            String rs = formatValue(r);
            return switch (op) {
                case "==" -> ls.equals(rs);
                case "!=" -> !ls.equals(rs);
                default -> throw new RuntimeException("Operator " + op + " not supported on strings");
            };
        }
        if (l instanceof Double || r instanceof Double) {
            double ld = toDouble(l);
            double rd = toDouble(r);
            return switch (op) {
                case "==" -> ld == rd;
                case "!=" -> ld != rd;
                case "<"  -> ld <  rd;
                case ">"  -> ld >  rd;
                case "<=" -> ld <= rd;
                case ">=" -> ld >= rd;
                default -> throw new RuntimeException("Unknown comparison: " + op);
            };
        }
        int li = toInt(l);
        int ri = toInt(r);
        return switch (op) {
            case "==" -> li == ri;
            case "!=" -> li != ri;
            case "<"  -> li <  ri;
            case ">"  -> li >  ri;
            case "<=" -> li <= ri;
            case ">=" -> li >= ri;
            default -> throw new RuntimeException("Unknown comparison: " + op);
        };
    }

    private static boolean truthy(Object o) {
        if (o instanceof Integer i) return i != 0;
        if (o instanceof String s) return !s.isEmpty();
        if (o instanceof List<?> list) return !list.isEmpty();
        if (o instanceof Boolean b) return b;
        return o != null;
    }

    private static int toInt(Object o) {
        if (o instanceof Integer i) return i;
        if (o instanceof Boolean b) return b ? 1 : 0;
        if (o instanceof OwEnumValue e) return e.ordinal;
        throw new RuntimeException("Expected number, got: " + o);
    }

    private static double toDouble(Object o) {
        if (o instanceof Double d) return d;
        if (o instanceof Integer i) return i;
        if (o instanceof Boolean b) return b ? 1 : 0;
        throw new RuntimeException("Expected number, got: " + o);
    }

    /** Render a double without a trailing ".0" when it is integer-valued. */
    static String formatDouble(double d) {
        if (Double.isNaN(d) || Double.isInfinite(d)) return String.valueOf(d);
        if (d == Math.rint(d) && Math.abs(d) < 1e15) return String.valueOf((long) d);
        return String.valueOf(d);
    }

    private static int toIndex(Object o) {
        int index = toInt(o);
        if (index < 0) throw new RuntimeException("Array index cannot be negative: " + index);
        return index;
    }

    private static void checkBounds(int index, int size) {
        if (index < 0 || index >= size) {
            throw new RuntimeException("Array index out of bounds: " + index + " (size " + size + ")");
        }
    }

    private static Object cloneValue(Object value) {
        if (value instanceof List<?> list) {
            List<Object> copy = new ArrayList<>(list.size());
            for (Object item : list) copy.add(cloneValue(item));
            return copy;
        }
        return value;
    }

    String formatValue(Object o) {
        if (o instanceof OwRecord rec) {
            StringBuilder sb = new StringBuilder("{");
            boolean first = true;
            for (Map.Entry<String, Object> e : rec.entrySet()) {
                if (!first) sb.append(", ");
                first = false;
                sb.append(e.getKey()).append(": ").append(formatValue(e.getValue()));
            }
            sb.append("}");
            return sb.toString();
        }
        if (o instanceof List<?> list) {
            StringBuilder sb = new StringBuilder("[");
            for (int i = 0; i < list.size(); i++) {
                if (i > 0) sb.append(", ");
                sb.append(formatValue(list.get(i)));
            }
            sb.append("]");
            return sb.toString();
        }
        if (o instanceof OwObject obj) {
            Ast.MethodDecl ts = findMethod(obj.cls, "to_string");
            if (ts != null && ts.params.isEmpty()) {
                return formatValue(invokeMethodDecl(obj, ts, List.of()));
            }
            return obj.toString();
        }
        if (o instanceof Double d) return formatDouble(d);
        return String.valueOf(o);
    }
}
