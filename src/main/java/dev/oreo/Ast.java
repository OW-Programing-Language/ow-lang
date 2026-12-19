package dev.oreo;

import java.util.*;

public class Ast {

    /** Source range is 1-based, end-column exclusive; unknown spans stay optional. */
    public static final class SourceSpan {
        public static final SourceSpan UNKNOWN = new SourceSpan("<source>", -1, -1, -1, -1);
        public final String source;
        public final int line, column, endLine, endColumn;
        public SourceSpan(String source, int line, int column, int endLine, int endColumn) {
            this.source = source;
            this.line = line;
            this.column = column;
            this.endLine = endLine;
            this.endColumn = endColumn;
        }
        public static SourceSpan from(Lexer.Token token) {
            return new SourceSpan(token.source, token.line, token.column,
                                  token.line, token.endColumn);
        }
        public String location() {
            return line > 0 ? source + ":" + line + ":" + column +
                    "-" + endLine + ":" + endColumn : "<unknown>";
        }
    }

    public static class Program {
        public final List<String> imports;
        public final List<FnDecl> functions;
        public final List<EnumDecl> enums;
        public final List<InterfaceDecl> interfaces;
        public final List<ClassDecl> classes;
        public final List<ModelDecl> models;
        public final List<ModuleTypeDecl> moduleTypes;
        public final List<ModuleDecl> modules;
        public final List<FunctorDecl> functors;
        public final List<FunctorTypeDecl> functorTypes;
        public final List<ModuleAliasDecl> moduleAliases;
        public final List<Stmt> mainBody; // may be null in imported (non-entry) files
        /** Program-wide variables, in declaration order (imports first). */
        public List<GlobalDecl> globals = List.of();

        /** Carries declared globals across passes that rebuild the program. */
        public Program withGlobals(List<GlobalDecl> declared) {
            this.globals = List.copyOf(declared);
            return this;
        }

        public Program(List<String> imports,
                       List<FnDecl> functions,
                       List<EnumDecl> enums,
                       List<InterfaceDecl> interfaces,
                       List<ClassDecl> classes,
                       List<ModelDecl> models,
                       List<Stmt> mainBody) {
            this.imports = imports;
            this.functions = functions;
            this.enums = enums;
            this.interfaces = interfaces;
            this.classes = classes;
            this.models = models;
            this.moduleTypes = List.of();
            this.modules = List.of();
            this.functors = List.of();
            this.functorTypes = List.of();
            this.moduleAliases = List.of();
            this.mainBody = mainBody;
        }

        public Program(List<String> imports,
                       List<FnDecl> functions,
                       List<EnumDecl> enums,
                       List<InterfaceDecl> interfaces,
                       List<ClassDecl> classes,
                       List<ModelDecl> models,
                       List<ModuleTypeDecl> moduleTypes,
                       List<ModuleDecl> modules,
                       List<FunctorDecl> functors,
                       List<Stmt> mainBody) {
            this(imports, functions, enums, interfaces, classes, models,
                 moduleTypes, modules, functors, List.of(), mainBody);
        }
        public Program(List<String> imports,
                       List<FnDecl> functions,
                       List<EnumDecl> enums,
                       List<InterfaceDecl> interfaces,
                       List<ClassDecl> classes,
                       List<ModelDecl> models,
                       List<ModuleTypeDecl> moduleTypes,
                       List<ModuleDecl> modules,
                       List<FunctorDecl> functors,
                       List<FunctorTypeDecl> functorTypes,
                       List<Stmt> mainBody) {
            this(imports, functions, enums, interfaces, classes, models,
                 moduleTypes, modules, functors, functorTypes, List.of(), mainBody);
        }
        public Program(List<String> imports,
                       List<FnDecl> functions,
                       List<EnumDecl> enums,
                       List<InterfaceDecl> interfaces,
                       List<ClassDecl> classes,
                       List<ModelDecl> models,
                       List<ModuleTypeDecl> moduleTypes,
                       List<ModuleDecl> modules,
                       List<FunctorDecl> functors,
                       List<FunctorTypeDecl> functorTypes,
                       List<ModuleAliasDecl> moduleAliases,
                       List<Stmt> mainBody) {
            this.imports = imports;
            this.functions = functions;
            this.enums = enums;
            this.interfaces = interfaces;
            this.classes = classes;
            this.models = models;
            this.moduleTypes = moduleTypes;
            this.modules = modules;
            this.functors = functors;
            this.functorTypes = functorTypes;
            this.moduleAliases = moduleAliases;
            this.mainBody = mainBody;
        }
    }

    /** Public module signature. Extra implementation methods remain hidden. */
    public static class ModuleTypeDecl {
        public final String name;
        public final List<MethodSig> methods;
        public final List<String> abstractTypes;
        public final Map<String, String> manifestTypes;
        public final List<String> includes;
        public final Map<String, String> nestedModules;
        public final SourceSpan span;
        public ModuleTypeDecl(String name, List<MethodSig> methods) {
            this(name, methods, List.of(), Map.of());
        }
        public ModuleTypeDecl(String name, List<MethodSig> methods, List<String> abstractTypes) {
            this(name, methods, abstractTypes, Map.of());
        }
        public ModuleTypeDecl(String name, List<MethodSig> methods, List<String> abstractTypes,
                              Map<String, String> manifestTypes) {
            this(name, methods, abstractTypes, manifestTypes, SourceSpan.UNKNOWN);
        }
        public ModuleTypeDecl(String name, List<MethodSig> methods, List<String> abstractTypes,
                              Map<String, String> manifestTypes, SourceSpan span) {
            this(name, methods, abstractTypes, manifestTypes, List.of(), span);
        }
        public ModuleTypeDecl(String name, List<MethodSig> methods, List<String> abstractTypes,
                              Map<String, String> manifestTypes, List<String> includes, SourceSpan span) {
            this(name, methods, abstractTypes, manifestTypes, includes, Map.of(), span);
        }
        public ModuleTypeDecl(String name, List<MethodSig> methods, List<String> abstractTypes,
                              Map<String, String> manifestTypes, List<String> includes,
                              Map<String, String> nestedModules, SourceSpan span) {
            this.name = name;
            this.methods = methods;
            this.abstractTypes = abstractTypes;
            this.manifestTypes = manifestTypes;
            this.includes = includes;
            this.nestedModules = nestedModules;
            this.span = span;
        }
    }

    /** Named module implementation as a statically checked set of exports. */
    public static class ModuleDecl {
        public final String name, signature;
        public final List<MethodDecl> methods;
        public final Map<String, String> typeAliases;
        public final Map<String, String> typeSharing;
        public final List<String> includes;
        public final List<ModuleDecl> nestedModules;
        public final List<ModuleTypeDecl> nestedSignatures;
        public final Map<String, String> lexicalChildren;
        public final SourceSpan span;
        public ModuleDecl(String name, String signature, List<MethodDecl> methods) {
            this(name, signature, methods, Map.of(), Map.of());
        }
        public ModuleDecl(String name, String signature, List<MethodDecl> methods,
                          Map<String, String> typeAliases) {
            this(name, signature, methods, typeAliases, Map.of());
        }
        public ModuleDecl(String name, String signature, List<MethodDecl> methods,
                          Map<String, String> typeAliases, Map<String, String> typeSharing) {
            this(name, signature, methods, typeAliases, typeSharing, SourceSpan.UNKNOWN);
        }
        public ModuleDecl(String name, String signature, List<MethodDecl> methods,
                          Map<String, String> typeAliases, Map<String, String> typeSharing,
                          SourceSpan span) {
            this(name, signature, methods, typeAliases, typeSharing, List.of(), span);
        }
        public ModuleDecl(String name, String signature, List<MethodDecl> methods,
                          Map<String, String> typeAliases, Map<String, String> typeSharing,
                          List<String> includes, SourceSpan span) {
            this(name, signature, methods, typeAliases, typeSharing, includes,
                 List.of(), List.of(), Map.of(), span);
        }
        public ModuleDecl(String name, String signature, List<MethodDecl> methods,
                          Map<String, String> typeAliases, Map<String, String> typeSharing,
                          List<String> includes, List<ModuleDecl> nestedModules,
                          List<ModuleTypeDecl> nestedSignatures,
                          Map<String, String> lexicalChildren, SourceSpan span) {
            this.name = name;
            this.signature = signature;
            this.methods = methods;
            this.typeAliases = typeAliases;
            this.typeSharing = typeSharing;
            this.includes = includes;
            this.nestedModules = nestedModules;
            this.nestedSignatures = nestedSignatures;
            this.lexicalChildren = lexicalChildren;
            this.span = span;
        }
    }

    /** An alias and its original native module share a single identity. */
    public static class ModuleAliasDecl {
        public final String name, target;
        public final SourceSpan span;
        public ModuleAliasDecl(String name, String target, SourceSpan span) {
            this.name = name;
            this.target = target;
            this.span = span;
        }
    }

    /** Signature of a higher-order functor value. */
    public static class FunctorTypeDecl {
        public final String name, inputSignature, outputSignature;
        public FunctorTypeDecl(String name, String inputSignature, String outputSignature) {
            this.name = name;
            this.inputSignature = inputSignature;
            this.outputSignature = outputSignature;
        }
    }

    /** Module-to-module functor with a checked input and output signature. */
    public static class FunctorDecl {
        public final String name, argument, inputSignature, outputSignature;
        public final List<MethodDecl> methods;
        public final Map<String, String> typeAliases;
        public final boolean generative;
        public final Map<String, String> typeSharing;
        public final String returnedFunctor;
        public final List<String> includes;
        public final SourceSpan span;
        public FunctorDecl(String name, String argument, String inputSignature,
                           String outputSignature, List<MethodDecl> methods) {
            this(name, argument, inputSignature, outputSignature, methods, Map.of(), false);
        }
        public FunctorDecl(String name, String argument, String inputSignature,
                           String outputSignature, List<MethodDecl> methods,
                           Map<String, String> typeAliases) {
            this(name, argument, inputSignature, outputSignature, methods, typeAliases, false);
        }
        public FunctorDecl(String name, String argument, String inputSignature,
                           String outputSignature, List<MethodDecl> methods,
                           Map<String, String> typeAliases, boolean generative) {
            this(name, argument, inputSignature, outputSignature, methods,
                 typeAliases, generative, Map.of());
        }
        public FunctorDecl(String name, String argument, String inputSignature,
                           String outputSignature, List<MethodDecl> methods,
                           Map<String, String> typeAliases, boolean generative,
                           Map<String, String> typeSharing) {
            this(name, argument, inputSignature, outputSignature,
                 methods, typeAliases, generative, typeSharing, null);
        }
        public FunctorDecl(String name, String argument, String inputSignature,
                           String outputSignature, List<MethodDecl> methods,
                           Map<String, String> typeAliases, boolean generative,
                           Map<String, String> typeSharing, String returnedFunctor) {
            this(name, argument, inputSignature, outputSignature, methods, typeAliases,
                 generative, typeSharing, returnedFunctor, SourceSpan.UNKNOWN);
        }
        public FunctorDecl(String name, String argument, String inputSignature,
                           String outputSignature, List<MethodDecl> methods,
                           Map<String, String> typeAliases, boolean generative,
                           Map<String, String> typeSharing, String returnedFunctor, SourceSpan span) {
            this(name, argument, inputSignature, outputSignature, methods, typeAliases,
                 generative, typeSharing, returnedFunctor, List.of(), span);
        }
        public FunctorDecl(String name, String argument, String inputSignature,
                           String outputSignature, List<MethodDecl> methods,
                           Map<String, String> typeAliases, boolean generative,
                           Map<String, String> typeSharing, String returnedFunctor,
                           List<String> includes, SourceSpan span) {
            this.includes = includes;
            this.name = name;
            this.argument = argument;
            this.inputSignature = inputSignature;
            this.outputSignature = outputSignature;
            this.methods = methods;
            this.typeAliases = typeAliases;
            this.generative = generative;
            this.typeSharing = typeSharing;
            this.returnedFunctor = returnedFunctor;
            this.span = span;
        }
    }

    /** A persisted record type: model Name: with typed fields. */
    public static class ModelDecl {
        public final String name;
        public final List<FieldDecl> fields;
        public ModelDecl(String name, List<FieldDecl> fields) {
            this.name = name;
            this.fields = fields;
        }
    }

    public static class FnDecl {
        public final String name;
        public final List<String> params;
        public final List<Stmt> body;
        public final List<String> annotations;
        /** Optional parameter and return annotations; null means unspecified. */
        public final List<String> paramTypes;
        public final String returnType;

        public FnDecl(String name, List<String> params, List<Stmt> body) {
            this(name, params, body, List.of());
        }
        public FnDecl(String name, List<String> params, List<Stmt> body, List<String> annotations) {
            this(name, params, body, annotations, Collections.nCopies(params.size(), null), null);
        }
        public FnDecl(String name, List<String> params, List<Stmt> body, List<String> annotations,
                      List<String> paramTypes, String returnType) {
            if (params.size() != paramTypes.size()) {
                throw new IllegalArgumentException("Function parameter/type arity mismatch");
            }
            this.name = name;
            this.params = List.copyOf(params);
            this.body = List.copyOf(body);
            this.annotations = List.copyOf(annotations);
            // List.copyOf rejects nulls, which are valid unspecified types.
            this.paramTypes = Collections.unmodifiableList(new ArrayList<>(paramTypes));
            this.returnType = returnType;
        }
    }

    // ---- OOP declarations ----

    public static class EnumDecl {
        public final String name;
        public final List<String> variants;
        public EnumDecl(String name, List<String> variants) {
            this.name = name;
            this.variants = variants;
        }
    }

    /** Interface methods may declare optional parameter/return types. */
    public static class MethodSig {
        public final String name;
        public final List<String> params;
        public final List<String> paramTypes;
        public final String returnType;
        public final SourceSpan span;
        public MethodSig(String name, List<String> params) {
            this(name, params, Collections.nCopies(params.size(), null), null);
        }
        public MethodSig(String name, List<String> params, List<String> paramTypes, String returnType) {
            this(name, params, paramTypes, returnType, SourceSpan.UNKNOWN);
        }
        public MethodSig(String name, List<String> params, List<String> paramTypes,
                         String returnType, SourceSpan span) {
            this.name = name;
            this.params = params;
            this.paramTypes = paramTypes;
            this.returnType = returnType;
            this.span = span;
        }
    }

    public static class InterfaceDecl {
        public final String name;
        public final List<MethodSig> methods;
        public InterfaceDecl(String name, List<MethodSig> methods) {
            this.name = name;
            this.methods = methods;
        }
    }

    public static class FieldDecl {
        public final String name;
        public final boolean isPrivate;
        public final String typeName;   // optional, may be null
        public final Expr defaultValue; // optional, may be null
        public final boolean injected;
        public FieldDecl(String name, boolean isPrivate, String typeName, Expr defaultValue) {
            this(name, isPrivate, typeName, defaultValue, false);
        }
        public FieldDecl(String name, boolean isPrivate, String typeName, Expr defaultValue,
                         boolean injected) {
            this.name = name;
            this.isPrivate = isPrivate;
            this.typeName = typeName;
            this.defaultValue = defaultValue;
            this.injected = injected;
        }
    }

    public static class MethodDecl {
        public final String name;
        public final boolean isPrivate;
        public final List<String> params;
        public final List<String> paramTypes;
        public final String returnType;
        public final List<Stmt> body;
        public final SourceSpan span;
        public final List<String> annotations;
        public MethodDecl(String name, boolean isPrivate, List<String> params, List<Stmt> body) {
            this(name, isPrivate, params, Collections.nCopies(params.size(), null), null, body);
        }
        public MethodDecl(String name, boolean isPrivate, List<String> params,
                          List<String> paramTypes, String returnType, List<Stmt> body) {
            this(name, isPrivate, params, paramTypes, returnType, body, SourceSpan.UNKNOWN);
        }
        public MethodDecl(String name, boolean isPrivate, List<String> params,
                          List<String> paramTypes, String returnType, List<Stmt> body,
                          SourceSpan span) {
            this(name, isPrivate, params, paramTypes, returnType, body, span, List.of());
        }
        public MethodDecl(String name, boolean isPrivate, List<String> params,
                          List<String> paramTypes, String returnType, List<Stmt> body,
                          SourceSpan span, List<String> annotations) {
            this.name = name;
            this.isPrivate = isPrivate;
            this.params = params;
            this.paramTypes = paramTypes;
            this.returnType = returnType;
            this.body = body;
            this.span = span;
            this.annotations = List.copyOf(annotations);
        }
    }

    public static class ClassDecl {
        public final String name;
        public final List<String> supers; // parent class and/or interfaces
        public final List<FieldDecl> fields;
        public final List<MethodDecl> methods;
        public final List<String> annotations;
        public ClassDecl(String name, List<String> supers,
                         List<FieldDecl> fields, List<MethodDecl> methods) {
            this(name, supers, fields, methods, List.of());
        }
        public ClassDecl(String name, List<String> supers,
                         List<FieldDecl> fields, List<MethodDecl> methods,
                         List<String> annotations) {
            this.name = name;
            this.supers = supers;
            this.fields = fields;
            this.methods = methods;
            this.annotations = List.copyOf(annotations);
        }
    }

    // ---- Statements ----

    public interface Stmt {}

    public static class SetStmt implements Stmt {
        public final String name;
        public final String typeName; // optional, may be null
        public final Expr value;
        public final SourceSpan span;
        public SetStmt(String name, String typeName, Expr value) {
            this(name, typeName, value, SourceSpan.UNKNOWN);
        }
        public SetStmt(String name, String typeName, Expr value, SourceSpan span) {
            this.name = name;
            this.typeName = typeName;
            this.value = value;
            this.span = span;
        }
    }

    public static class SetIndexStmt implements Stmt {
        public final String name;
        public final Expr index;
        public final Expr value;
        public SetIndexStmt(String name, Expr index, Expr value) {
            this.name = name;
            this.index = index;
            this.value = value;
        }
    }

    /** set target.field: value */
    public static class SetFieldStmt implements Stmt {
        public final Expr target;
        public final String field;
        public final Expr value;
        public SetFieldStmt(Expr target, String field, Expr value) {
            this.target = target;
            this.field = field;
            this.value = value;
        }
    }

    public static class PrintStmt implements Stmt {
        public final Expr value;
        public PrintStmt(Expr value) { this.value = value; }
    }

    public static class IfStmt implements Stmt {
        public final Expr condition;
        public final List<Stmt> thenBody;
        public final List<Stmt> elseBody;
        public IfStmt(Expr condition, List<Stmt> thenBody, List<Stmt> elseBody) {
            this.condition = condition;
            this.thenBody = thenBody;
            this.elseBody = elseBody;
        }
    }

    /** global name type: initializer — one slot shared by every function. */
    public static class GlobalDecl {
        public final String name, typeName;
        public final Expr value;
        public final SourceSpan span;
        public GlobalDecl(String name, String typeName, Expr value, SourceSpan span) {
            this.name = name; this.typeName = typeName; this.value = value; this.span = span;
        }
    }

    /** Leaves the innermost enclosing loop. */
    public static class BreakStmt implements Stmt {}

    /** Starts the next iteration of the innermost enclosing loop. */
    public static class ContinueStmt implements Stmt {}

    public static class WhileStmt implements Stmt {
        public final Expr condition;
        public final List<Stmt> body;
        public WhileStmt(Expr condition, List<Stmt> body) {
            this.condition = condition;
            this.body = body;
        }
    }

    public static class TryStmt implements Stmt {
        public final List<Stmt> tryBody;
        public final String catchName;
        public final List<Stmt> catchBody;
        public final List<Stmt> finallyBody;
        public TryStmt(List<Stmt> tryBody, String catchName, List<Stmt> catchBody) {
            this(tryBody, catchName, catchBody, null);
        }
        public TryStmt(List<Stmt> tryBody, String catchName, List<Stmt> catchBody,
                       List<Stmt> finallyBody) {
            this.tryBody = tryBody;
            this.catchName = catchName;
            this.catchBody = catchBody;
            this.finallyBody = finallyBody;
        }
    }

    public static class ThrowStmt implements Stmt {
        public final Expr value;
        public ThrowStmt(Expr value) { this.value = value; }
    }

    public static class CaseClause {
        public final List<Expr> values; // one or more matched values
        public final List<Stmt> body;
        public CaseClause(List<Expr> values, List<Stmt> body) {
            this.values = values;
            this.body = body;
        }
    }

    public static class SwitchStmt implements Stmt {
        public final Expr subject;
        public final List<CaseClause> cases;
        public final List<Stmt> defaultBody; // may be null
        public SwitchStmt(Expr subject, List<CaseClause> cases, List<Stmt> defaultBody) {
            this.subject = subject;
            this.cases = cases;
            this.defaultBody = defaultBody;
        }
    }

    public static class ReturnStmt implements Stmt {
        public final Expr value;
        public ReturnStmt(Expr value) { this.value = value; }
    }

    /** save Model: recordExpr */
    public static class SaveStmt implements Stmt {
        public final String model;
        public final Expr record;
        public SaveStmt(String model, Expr record) {
            this.model = model;
            this.record = record;
        }
    }

    /** route "METHOD /path": <inline handler body> */
    public static class RouteStmt implements Stmt {
        public final String spec;
        public final List<Stmt> body;
        public RouteStmt(String spec, List<Stmt> body) {
            this.spec = spec;
            this.body = body;
        }
    }

    /** respond: value  (sends an HTTP response from inside a route handler) */
    public static class RespondStmt implements Stmt {
        public final Expr value;
        public RespondStmt(Expr value) { this.value = value; }
    }

    /** serve: port  (starts the web server and blocks) */
    public static class ServeStmt implements Stmt {
        public final Expr port;
        public ServeStmt(Expr port) { this.port = port; }
    }

    /** delete Model [where cond] */
    public static class DeleteStmt implements Stmt {
        public final String model;
        public final Expr where; // may be null (delete all)
        public DeleteStmt(String model, Expr where) {
            this.model = model;
            this.where = where;
        }
    }

    public static class CallStmt implements Stmt {
        public final Expr call; // CallExpr or MethodCall
        public CallStmt(Expr call) { this.call = call; }
    }

    // ---- Expressions ----

    public interface Expr {}

    public static class FloatLit implements Expr {
        public final double value;
        public FloatLit(double value) { this.value = value; }
    }

    public static class IntLit implements Expr {
        public final int value;
        public IntLit(int value) { this.value = value; }
    }

    public static class StringLit implements Expr {
        public final String value;
        public StringLit(String value) { this.value = value; }
    }

    public static class BoolLit implements Expr {
        public final boolean value;
        public BoolLit(boolean value) { this.value = value; }
    }

    public static class ArrayLit implements Expr {
        public final List<Expr> elements;
        public ArrayLit(List<Expr> elements) { this.elements = elements; }
    }

    /** { key: expr, key: expr } record/map literal (insertion-ordered). */
    public static class MapLit implements Expr {
        public final List<String> keys;
        public final List<Expr> values;
        public MapLit(List<String> keys, List<Expr> values) {
            this.keys = keys;
            this.values = values;
        }
    }

    /** find Model [where cond] → array of records */
    public static class FindExpr implements Expr {
        public final String model;
        public final Expr where; // may be null (all rows)
        public FindExpr(String model, Expr where) {
            this.model = model;
            this.where = where;
        }
    }

    public static class Var implements Expr {
        public final String name;
        public Var(String name) { this.name = name; }
    }

    public static class BinOp implements Expr {
        public final String op;
        public final Expr left, right;
        public final SourceSpan span;
        public BinOp(String op, Expr left, Expr right) {
            this(op, left, right, SourceSpan.UNKNOWN);
        }
        public BinOp(String op, Expr left, Expr right, SourceSpan span) {
            this.op = op; this.left = left; this.right = right; this.span = span;
        }
    }

    /** Short-circuit "and"/"or", or "not" (right is null). Yields 1 or 0. */
    public static class Logic implements Expr {
        public final String op;
        public final Expr left, right;
        public Logic(String op, Expr left, Expr right) {
            this.op = op; this.left = left; this.right = right;
        }
    }

    public static class Compare implements Expr {
        public final String op;
        public final Expr left, right;
        public Compare(String op, Expr left, Expr right) {
            this.op = op; this.left = left; this.right = right;
        }
    }

    public static class CallExpr implements Expr {
        public final String name;
        public final List<Expr> args;
        public final int line;
        public final SourceSpan span;
        public CallExpr(String name, List<Expr> args) { this(name, args, -1); }
        public CallExpr(String name, List<Expr> args, int line) {
            this(name, args, new SourceSpan("<source>", line, -1, line, -1));
        }
        public CallExpr(String name, List<Expr> args, SourceSpan span) {
            this.name = name; this.args = args; this.line = span.line; this.span = span;
        }
    }

    public static class IndexExpr implements Expr {
        public final Expr target;
        public final Expr index;
        public IndexExpr(Expr target, Expr index) {
            this.target = target;
            this.index = index;
        }
    }

    /** target.field  (also used for EnumName.Variant) */
    public static class FieldAccess implements Expr {
        public final Expr target;
        public final String field;
        public FieldAccess(Expr target, String field) {
            this.target = target;
            this.field = field;
        }
    }

    /** target.method(args) */
    public static class MethodCall implements Expr {
        public final Expr target;
        public final String method;
        public final List<Expr> args;
        public final int line;
        public final SourceSpan span;
        public MethodCall(Expr target, String method, List<Expr> args) {
            this(target, method, args, -1);
        }
        public MethodCall(Expr target, String method, List<Expr> args, int line) {
            this(target, method, args, new SourceSpan("<source>", line, -1, line, -1));
        }
        public MethodCall(Expr target, String method, List<Expr> args, SourceSpan span) {
            this.target = target;
            this.method = method;
            this.args = args;
            this.line = span.line;
            this.span = span;
        }
    }

    /** new ClassName(args) */
    public static class NewExpr implements Expr {
        public final String className;
        public final List<Expr> args;
        public NewExpr(String className, List<Expr> args) {
            this.className = className;
            this.args = args;
        }
    }
}
