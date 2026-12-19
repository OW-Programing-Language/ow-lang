package dev.oreo;

import java.util.*;
import static dev.oreo.Lexer.Type;

public class Parser {

    private final List<Lexer.Token> t;
    private int p = 0;
    private int loopDepth = 0;
    private int forSerial = 0;

    public Parser(List<Lexer.Token> tokens) { this.t = tokens; }

    public Ast.Program parseProgram() {
        List<Ast.FnDecl> fns = new ArrayList<>();
        List<Ast.EnumDecl> enums = new ArrayList<>();
        List<Ast.InterfaceDecl> interfaces = new ArrayList<>();
        List<Ast.ClassDecl> classes = new ArrayList<>();
        List<Ast.ModelDecl> models = new ArrayList<>();
        List<Ast.ModuleTypeDecl> moduleTypes = new ArrayList<>();
        List<Ast.ModuleDecl> modules = new ArrayList<>();
        List<Ast.ModuleAliasDecl> moduleAliases = new ArrayList<>();
        List<Ast.FunctorDecl> functors = new ArrayList<>();
        List<Ast.FunctorTypeDecl> functorTypes = new ArrayList<>();
        List<String> imports = new ArrayList<>();
        List<Ast.GlobalDecl> globals = new ArrayList<>();
        List<Ast.Stmt> mainBody = null;

        consumeNewlines();
        while (!check(Type.EOF)) {
            if (check(Type.NEWLINE)) { p++; continue; }

            if (matchIdent("import")) {
                imports.add(expect(Type.STRING).text);
                if (check(Type.NEWLINE)) p++;
            } else if (check(Type.AT)) {
                List<String> annotations = parseAnnotations();
                if (matchIdent("fn")) {
                    validateAnnotations(annotations, Set.of("Test", "BeforeEach", "AfterEach"), "function");
                    fns.add(parseFnDecl(annotations));
                } else if (matchIdent("class")) {
                    validateAnnotations(annotations, Set.of("Service", "Controller", "Repository", "Native"), "class");
                    classes.add(parseClass(annotations));
                } else {
                    throw err("OW annotation must precede a function or class");
                }
            } else if (matchIdent("global")) {
                globals.add(parseGlobal());
            } else if (matchIdent("extern")) {
                if (!matchIdent("fn")) throw err("Expected fn after extern");
                fns.add(parseExternFn());
            } else if (matchIdent("fn")) {
                fns.add(parseFnDecl());
            } else if (matchIdent("enum")) {
                enums.add(parseEnum());
            } else if (matchIdent("interface")) {
                interfaces.add(parseInterface());
            } else if (matchIdent("class")) {
                classes.add(parseClass());
            } else if (matchIdent("module_type")) {
                moduleTypes.add(parseModuleType());
            } else if (matchIdent("module")) {
                int saved = p;
                expect(Type.IDENT);
                while (match(Type.DOT)) expect(Type.IDENT);
                boolean alias = check(Type.ASSIGN);
                p = saved;
                if (alias) moduleAliases.add(parseModuleAlias());
                else modules.add(parseModule());
            } else if (matchIdent("functor_type")) {
                functorTypes.add(parseFunctorType());
            } else if (matchIdent("functor")) {
                functors.add(parseFunctor(false));
            } else if (matchIdent("functor_gen")) {
                functors.add(parseFunctor(true));
            } else if (matchIdent("model")) {
                models.add(parseModel());
            } else if (matchIdent("main")) {
                if (mainBody != null) throw err("Duplicate 'main' block");
                mainBody = parseBlockHeaderless();
            } else {
                throw err("Expected 'import', 'global', 'fn', 'enum', 'interface', 'class', 'model', 'module_type', 'module', 'functor' or 'main' at top level, got "
                        + peek().type + (peek().type == Type.IDENT ? "(" + peek().text + ")" : ""));
            }
            consumeNewlines();
        }

        // 'main' is required for the entry file; imported files may omit it.
        // That check is enforced at run time (Interpreter.run).
        return new Ast.Program(imports, fns, enums, interfaces, classes, models,
                               moduleTypes, modules, functors, functorTypes,
                               moduleAliases, mainBody).withGlobals(globals);
    }

    // global name type: expr
    private Ast.GlobalDecl parseGlobal() {
        Lexer.Token name = expect(Type.IDENT);
        String type = expect(Type.IDENT).text;
        expect(Type.COLON);
        Ast.Expr value = parseExpr();
        expect(Type.NEWLINE);
        return new Ast.GlobalDecl(name.text, type, value, Ast.SourceSpan.from(name));
    }

    private List<String> parseAnnotations() {
        List<String> annotations = new ArrayList<>();
        Set<String> names = new HashSet<>();
        while (match(Type.AT)) {
            String name = expect(Type.IDENT).text;
            if (!Set.of("Test", "BeforeEach", "AfterEach", "Service", "Controller",
                        "Inject", "GetMapping", "PostMapping", "Transactional", "Repository", "Native").contains(name))
                throw err("Unsupported OW annotation @" + name);
            if (!names.add(name)) throw err("Duplicate OW annotation @" + name);
            String annotation = name;
            if (name.equals("Repository")) {
                expect(Type.LPAREN);
                String table = expect(Type.STRING).text;
                expect(Type.COMMA);
                String idColumn = expect(Type.STRING).text;
                expect(Type.RPAREN);
                if (!table.matches("[A-Za-z_][A-Za-z_0-9]{0,62}") ||
                        !idColumn.matches("[A-Za-z_][A-Za-z_0-9]{0,62}"))
                    throw err("@Repository requires safe literal SQL table and ID identifiers");
                annotation = "Repository:" + table + ":" + idColumn;
            } else if (name.equals("GetMapping") || name.equals("PostMapping")) {
                expect(Type.LPAREN);
                String route = expect(Type.STRING).text;
                expect(Type.RPAREN);
                if (!route.startsWith("/") || route.isBlank() ||
                        route.contains("?") || route.contains("#") ||
                        route.contains(" ") || route.contains("\\"))
                    throw err("@" + name + " requires an absolute URL path without query or fragment");
                annotation += ":" + route;
            }
            annotations.add(annotation);
            expect(Type.NEWLINE);
            consumeNewlines();
        }
        return annotations;
    }

    private void validateAnnotations(List<String> annotations, Set<String> allowed, String target) {
        for (String annotation : annotations) {
            String name = annotation.contains(":") ?
                    annotation.substring(0, annotation.indexOf(':')) : annotation;
            if (!allowed.contains(name))
                throw err("@" + name + " cannot annotate a " + target);
        }
    }

    private Ast.FnDecl parseFnDecl() {
        return parseFnDecl(List.of());
    }

    private Ast.FnDecl parseFnDecl(List<String> annotations) {
        String name = expect(Type.IDENT).text;
        ParamSpec params = parseTypedParamList();
        String legacyReturnType = parseReturnType();
        FunctionBody body = parseFunctionBody(legacyReturnType);
        return new Ast.FnDecl(name, params.names, body.statements(), annotations,
                              params.types, body.returnType());
    }

    // Native foreign declarations have no body and use an explicit C ABI.
    private Ast.FnDecl parseExternFn() {
        String name = expect(Type.IDENT).text;
        ParamSpec params = parseTypedParamList();
        String result = parseReturnType();
        if (!Set.of("int", "float", "ptr").contains(result == null ? "" : result))
            throw err("extern fn requires explicit -> int, float or ptr");
        for (String type : params.types) {
            if (!Set.of("int", "string", "float", "ptr", "callback_int").contains(type == null ? "" : type))
                throw err("extern fn parameters must be int, float, string, ptr or callback_int");
        }
        expect(Type.NEWLINE);
        return new Ast.FnDecl(name, params.names, List.of(),
                List.of("NativeExtern"), params.types, result);
    }

    // enum Name:
    //   Variant
    //   Variant
    private Ast.EnumDecl parseEnum() {
        String name = expect(Type.IDENT).text;
        expect(Type.COLON);
        expect(Type.NEWLINE);
        expect(Type.INDENT);
        List<String> variants = new ArrayList<>();
        while (!check(Type.DEDENT) && !check(Type.EOF)) {
            if (check(Type.NEWLINE)) { p++; continue; }
            variants.add(expect(Type.IDENT).text);
            expect(Type.NEWLINE);
        }
        expect(Type.DEDENT);
        if (variants.isEmpty()) throw err("enum '" + name + "' has no variants");
        return new Ast.EnumDecl(name, variants);
    }

    // interface Name:
    //   fn method(params)
    private Ast.InterfaceDecl parseInterface() {
        String name = expect(Type.IDENT).text;
        expect(Type.COLON);
        expect(Type.NEWLINE);
        expect(Type.INDENT);
        List<Ast.MethodSig> methods = new ArrayList<>();
        while (!check(Type.DEDENT) && !check(Type.EOF)) {
            if (check(Type.NEWLINE)) { p++; continue; }
            if (!matchIdent("fn")) throw err("interface body expects 'fn' signatures");
            String m = expect(Type.IDENT).text;
            ParamSpec params = parseTypedParamList();
            String returnType = parseSignatureReturnType();
            methods.add(new Ast.MethodSig(m, params.names, params.types, returnType));
        }
        expect(Type.DEDENT);
        return new Ast.InterfaceDecl(name, methods);
    }

    private Ast.ModuleTypeDecl parseModuleType() {
        Lexer.Token nameToken = expect(Type.IDENT);
        String name = nameToken.text;
        while (match(Type.DOT)) name += "." + expect(Type.IDENT).text;
        expect(Type.COLON);
        expect(Type.NEWLINE);
        expect(Type.INDENT);
        List<String> abstractTypes = new ArrayList<>();
        Map<String, String> manifestTypes = new LinkedHashMap<>();
        List<Ast.MethodSig> methods = new ArrayList<>();
        List<String> includes = new ArrayList<>();
        Map<String, String> nestedModules = new LinkedHashMap<>();
        while (!check(Type.DEDENT) && !check(Type.EOF)) {
            if (check(Type.NEWLINE)) { p++; continue; }
            if (matchIdent("module")) {
                String child = expect(Type.IDENT).text;
                expect(Type.COLON);
                String required = parseQualifiedModuleName();
                expect(Type.NEWLINE);
                if (nestedModules.putIfAbsent(child, required) != null)
                    throw err("duplicate nested signature member " + child);
            } else if (matchIdent("include")) {
                includes.add(parseQualifiedModuleName());
                expect(Type.NEWLINE);
            } else if (matchIdent("type")) {
                String member = expect(Type.IDENT).text;
                abstractTypes.add(member);
                if (match(Type.COLON)) {
                    manifestTypes.put(member, parseTypePath());
                }
                expect(Type.NEWLINE);
            } else if (matchIdent("fn")) {
                Lexer.Token method = expect(Type.IDENT);
                ParamSpec params = parseTypedParamList();
                String result = parseSignatureReturnType();
                methods.add(new Ast.MethodSig(method.text, params.names, params.types,
                                              result, Ast.SourceSpan.from(method)));
            } else {
                throw err("module_type expects 'module', 'include', 'type' or 'fn' declaration");
            }
        }
        expect(Type.DEDENT);
        return new Ast.ModuleTypeDecl(name, methods, abstractTypes, manifestTypes,
                                      includes, nestedModules, Ast.SourceSpan.from(nameToken));
    }

    // module Alias = Warehouse or module Shop.Inventory = Warehouse
    private Ast.ModuleAliasDecl parseModuleAlias() {
        Lexer.Token first = expect(Type.IDENT);
        String name = first.text;
        while (match(Type.DOT)) name += "." + expect(Type.IDENT).text;
        expect(Type.ASSIGN);
        String target = expect(Type.IDENT).text;
        while (match(Type.DOT)) target += "." + expect(Type.IDENT).text;
        expect(Type.NEWLINE);
        return new Ast.ModuleAliasDecl(name, target, Ast.SourceSpan.from(first));
    }

    // module Name: SIGNATURE
    //   fn export(args) -> type:
    //     ...
    private Ast.ModuleDecl parseModule() {
        Lexer.Token nameToken = expect(Type.IDENT);
        String name = nameToken.text;
        while (match(Type.DOT)) name += "." + expect(Type.IDENT).text;
        expect(Type.COLON);
        String signature = parseQualifiedModuleName();
        Map<String, String> sharing = new LinkedHashMap<>();
        while (matchIdent("with_type")) {
            String member = expect(Type.IDENT).text;
            expect(Type.ASSIGN);
            String path = parseTypePath();
            if (sharing.putIfAbsent(member, path) != null)
                throw err("duplicate with_type constraint " + member);
        }
        // A trailing colon is accepted when a with_type constraint is present.
        // Existing 'module Name: SIGNATURE' syntax remains unchanged.
        if (!sharing.isEmpty()) match(Type.COLON);
        ModuleMembers members = parseModuleMethods();
        if (members.returnedFunctor != null)
            throw err("module may not return a functor");
        return new Ast.ModuleDecl(name, signature, members.methods, members.typeAliases,
                                  sharing, members.includes, members.nestedModules,
                                  members.nestedSignatures, Map.of(),
                                  Ast.SourceSpan.from(nameToken));
    }

    // functor_type FACTORY(INPUT) -> OUTPUT
    private Ast.FunctorTypeDecl parseFunctorType() {
        String name = expect(Type.IDENT).text;
        expect(Type.LPAREN);
        String input = parseQualifiedModuleName();
        expect(Type.RPAREN);
        expect(Type.MINUS);
        expect(Type.GT);
        String output = parseQualifiedModuleName();
        expect(Type.NEWLINE);
        return new Ast.FunctorTypeDecl(name, input, output);
    }

    // functor Make(Dependency: INPUT) -> OUTPUT:
    //   fn export(args) -> type:
    //     ...
    private Ast.FunctorDecl parseFunctor(boolean generative) {
        Lexer.Token nameToken = expect(Type.IDENT);
        String name = nameToken.text;
        expect(Type.LPAREN);
        String argument = expect(Type.IDENT).text;
        expect(Type.COLON);
        String input = parseQualifiedModuleName();
        expect(Type.RPAREN);
        expect(Type.MINUS);
        expect(Type.GT);
        String output = parseQualifiedModuleName();
        Map<String, String> sharing = new LinkedHashMap<>();
        while (matchIdent("with_type")) {
            String typeMember = expect(Type.IDENT).text;
            expect(Type.ASSIGN);
            String path = parseTypePath();
            if (sharing.putIfAbsent(typeMember, path) != null)
                throw err("duplicate with_type constraint " + typeMember);
        }
        expect(Type.COLON);
        ModuleMembers members = parseModuleMethods();
        if (!members.nestedModules.isEmpty() || !members.nestedSignatures.isEmpty())
            throw err("lexical nested module declarations inside functors are not yet supported");
        return new Ast.FunctorDecl(name, argument, input, output,
                                   members.methods, members.typeAliases, generative,
                                   sharing, members.returnedFunctor, members.includes,
                                   Ast.SourceSpan.from(nameToken));
    }

    private String parseQualifiedModuleName() {
        String name = expect(Type.IDENT).text;
        while (match(Type.DOT)) name += "." + expect(Type.IDENT).text;
        return name;
    }

    private String parseTypePath() {
        String name = expect(Type.IDENT).text;
        if (match(Type.DOT)) name += "." + expect(Type.IDENT).text;
        return name;
    }

    private record ModuleMembers(List<Ast.MethodDecl> methods, Map<String, String> typeAliases,
                                 List<String> includes, List<Ast.ModuleDecl> nestedModules,
                                 List<Ast.ModuleTypeDecl> nestedSignatures,
                                 String returnedFunctor) {}

    private ModuleMembers parseModuleMethods() {
        expect(Type.NEWLINE);
        expect(Type.INDENT);
        List<Ast.MethodDecl> methods = new ArrayList<>();
        Map<String, String> typeAliases = new LinkedHashMap<>();
        List<String> includes = new ArrayList<>();
        List<Ast.ModuleDecl> nestedModules = new ArrayList<>();
        List<Ast.ModuleTypeDecl> nestedSignatures = new ArrayList<>();
        String returnedFunctor = null;
        while (!check(Type.DEDENT) && !check(Type.EOF)) {
            if (check(Type.NEWLINE)) { p++; continue; }
            if (matchIdent("include")) {
                includes.add(parseQualifiedModuleName());
                expect(Type.NEWLINE);
            } else if (matchIdent("module_type")) {
                nestedSignatures.add(parseModuleType());
            } else if (matchIdent("module")) {
                nestedModules.add(parseModule());
            } else if (matchIdent("type")) {
                String name = expect(Type.IDENT).text;
                expect(Type.COLON);
                String representation = parseTypePath();
                expect(Type.NEWLINE);
                if (typeAliases.putIfAbsent(name, representation) != null) {
                    throw err("duplicate module type member " + name);
                }
            } else if (matchIdent("fn")) {
                methods.add(parseMethod());
            } else if (matchIdent("return_functor")) {
                if (returnedFunctor != null) throw err("duplicate return_functor");
                expect(Type.COLON);
                returnedFunctor = expect(Type.IDENT).text;
                expect(Type.NEWLINE);
            } else {
                throw err("module body expects 'module', 'module_type', 'include', 'type', 'fn' or 'return_functor' declarations");
            }
        }
        expect(Type.DEDENT);
        return new ModuleMembers(methods, typeAliases, includes, nestedModules, nestedSignatures,
                                 returnedFunctor);
    }

    // class Name[(Super, Iface...)]:
    //   field [private|public] name [type] [: default]
    //   fn [private|public] name(params): body
    private Ast.ClassDecl parseClass() {
        return parseClass(List.of());
    }

    private Ast.ClassDecl parseClass(List<String> annotations) {
        String name = expect(Type.IDENT).text;
        List<String> supers = new ArrayList<>();
        if (match(Type.LPAREN)) {
            if (!check(Type.RPAREN)) {
                supers.add(expect(Type.IDENT).text);
                while (match(Type.COMMA)) supers.add(expect(Type.IDENT).text);
            }
            expect(Type.RPAREN);
        }
        expect(Type.COLON);
        expect(Type.NEWLINE);
        boolean generatedRepository = annotations.stream().anyMatch(a -> a.startsWith("Repository:"));
        if (generatedRepository && annotations.size() != 1)
            throw err("@Repository cannot be combined with other OW stereotypes");
        // Generated repositories have no handwritten body; no INDENT token
        // exists when the next declaration is already at top level.
        if (generatedRepository && !check(Type.INDENT))
            return new Ast.ClassDecl(name, supers, List.of(), List.of(), annotations);
        expect(Type.INDENT);

        List<Ast.FieldDecl> fields = new ArrayList<>();
        List<Ast.MethodDecl> methods = new ArrayList<>();
        while (!check(Type.DEDENT) && !check(Type.EOF)) {
            if (check(Type.NEWLINE)) { p++; continue; }
            if (matchIdent("field")) {
                fields.add(parseField());
            } else if (check(Type.AT)) {
                List<String> memberAnnotations = parseAnnotations();
                if (matchIdent("field")) {
                    validateAnnotations(memberAnnotations, Set.of("Inject"), "field");
                    fields.add(parseField(true));
                } else if (matchIdent("fn")) {
                    validateAnnotations(memberAnnotations, Set.of("Test", "BeforeEach", "AfterEach",
                            "GetMapping", "PostMapping", "Transactional"), "method");
                    if (memberAnnotations.stream().anyMatch(a ->
                            a.startsWith("GetMapping:") || a.startsWith("PostMapping:"))) {
                        if (!annotations.contains("Controller"))
                            throw err("@GetMapping/@PostMapping requires @Controller");
                        if (memberAnnotations.stream().filter(a ->
                                a.startsWith("GetMapping:") || a.startsWith("PostMapping:")).count() != 1)
                            throw err("A controller method can declare only one HTTP mapping");
                    }
                    methods.add(parseMethod(memberAnnotations));
                } else {
                    throw err("OW member annotation must precede a field or method");
                }
            } else if (matchIdent("fn")) {
                methods.add(parseMethod());
            } else {
                throw err("class body expects 'field', 'fn' or test annotation, got "
                        + peek().type + (peek().type == Type.IDENT ? "(" + peek().text + ")" : ""));
            }
        }
        expect(Type.DEDENT);
        if (annotations.stream().anyMatch(a -> a.startsWith("Repository:")) &&
                (!fields.isEmpty() || !methods.isEmpty() || !supers.isEmpty()))
            throw err("@Repository declares a generated persistence adapter: no fields, methods or inheritance");
        return new Ast.ClassDecl(name, supers, fields, methods, annotations);
    }

    private Ast.FieldDecl parseField() {
        return parseField(false);
    }

    private Ast.FieldDecl parseField(boolean injected) {
        boolean isPrivate = parseVisibility();
        String name = expect(Type.IDENT).text;
        String typeName = null;
        if (check(Type.IDENT)) {
            typeName = expect(Type.IDENT).text;
        }
        Ast.Expr def = null;
        if (match(Type.COLON)) {
            def = parseExpr();
        }
        expect(Type.NEWLINE);
        if (injected && (typeName == null || def != null))
            throw err("@Inject field requires a concrete type and no initializer");
        return new Ast.FieldDecl(name, isPrivate, typeName, def, injected);
    }

    private Ast.MethodDecl parseMethod() {
        return parseMethod(List.of());
    }

    private Ast.MethodDecl parseMethod(List<String> annotations) {
        boolean isPrivate = parseVisibility();
        Lexer.Token nameToken = expect(Type.IDENT);
        ParamSpec params = parseTypedParamList();
        String legacyReturnType = parseReturnType();
        FunctionBody body = parseFunctionBody(legacyReturnType);
        return new Ast.MethodDecl(nameToken.text, isPrivate, params.names, params.types,
                                  body.returnType(), body.statements(),
                                  Ast.SourceSpan.from(nameToken), annotations);
    }

    private record ParamSpec(List<String> names, List<String> types) {}
    private record FunctionBody(String returnType, List<Ast.Stmt> statements) {}

    // Preferred YAML-style parameter types: fn add(a: int, b: int):
    // Legacy `fn add(a int, b int):` and untyped parameters stay valid.
    // Shared by functions, class/module methods, interfaces and module types.
    private ParamSpec parseTypedParamList() {
        expect(Type.LPAREN);
        List<String> names = new ArrayList<>();
        List<String> types = new ArrayList<>();
        if (!check(Type.RPAREN)) {
            do {
                names.add(expect(Type.IDENT).text);
                String type = null;
                if (match(Type.COLON)) {
                    type = expect(Type.IDENT).text;
                } else if (check(Type.IDENT)) {
                    type = expect(Type.IDENT).text;
                }
                types.add(type);
            } while (match(Type.COMMA));
        }
        expect(Type.RPAREN);
        return new ParamSpec(names, types);
    }

    // Retain the old arrow notation for backwards compatibility.
    private String parseReturnType() {
        if (match(Type.MINUS)) {
            expect(Type.GT);
            return expect(Type.IDENT).text;
        }
        return null;
    }

    /**
     * Signature-only methods (interfaces and module_type) may use either
     * legacy `fn f(x int) -> int` or:
     *
     * fn f(x: int):
     *   returns: int
     */
    private String parseSignatureReturnType() {
        String legacy = parseReturnType();
        if (!match(Type.COLON)) {
            expect(Type.NEWLINE);
            return legacy;
        }
        if (legacy != null) {
            throw err("Return type cannot be declared with both '->' and 'returns:'");
        }
        expect(Type.NEWLINE);
        expect(Type.INDENT);
        if (!matchIdent("returns")) {
            throw err("Signature block must begin with 'returns:'");
        }
        expect(Type.COLON);
        String result = expect(Type.IDENT).text;
        expect(Type.NEWLINE);
        expect(Type.DEDENT);
        return result;
    }

    /**
     * Function and method bodies may begin with one YAML-style return type:
     *
     * fn greet(name: string):
     *   returns: string
     *   return: "Hello " + name
     *
     * The `returns:` declaration is metadata, not an executable statement.
     * It must be first and cannot be combined with the old `-> type` header.
     * Other statement blocks keep using parseBlockHeaderless().
     */
    private FunctionBody parseFunctionBody(String legacyReturnType) {
        loopDepth = 0;
        expect(Type.COLON);
        expect(Type.NEWLINE);
        expect(Type.INDENT);
        while (check(Type.NEWLINE)) p++;
        String returnType = legacyReturnType;
        if (matchIdent("returns")) {
            if (legacyReturnType != null) {
                throw err("Return type cannot be declared with both '->' and 'returns:'");
            }
            expect(Type.COLON);
            returnType = expect(Type.IDENT).text;
            expect(Type.NEWLINE);
        }
        List<Ast.Stmt> statements = parseStmtsUntilDedent();
        expect(Type.DEDENT);
        return new FunctionBody(returnType, statements);
    }

    // model Name:
    //   field_name [type]
    private Ast.ModelDecl parseModel() {
        String name = expect(Type.IDENT).text;
        expect(Type.COLON);
        expect(Type.NEWLINE);
        expect(Type.INDENT);
        List<Ast.FieldDecl> fields = new ArrayList<>();
        while (!check(Type.DEDENT) && !check(Type.EOF)) {
            if (check(Type.NEWLINE)) { p++; continue; }
            String fname = expect(Type.IDENT).text;
            String type = null;
            if (check(Type.IDENT)) type = expect(Type.IDENT).text;
            expect(Type.NEWLINE);
            fields.add(new Ast.FieldDecl(fname, false, type, null));
        }
        expect(Type.DEDENT);
        return new Ast.ModelDecl(name, fields);
    }

    private boolean parseVisibility() {
        if (matchIdent("private")) return true;
        if (matchIdent("public")) return false;
        return false; // default public
    }

    /** Parses ": NEWLINE INDENT stmts DEDENT" — header keyword already consumed. */
    private List<Ast.Stmt> parseBlockHeaderless() {
        expect(Type.COLON);
        expect(Type.NEWLINE);
        expect(Type.INDENT);
        List<Ast.Stmt> body = parseStmtsUntilDedent();
        expect(Type.DEDENT);
        return body;
    }

    private List<Ast.Stmt> parseStmtsUntilDedent() {
        List<Ast.Stmt> body = new ArrayList<>();
        while (!check(Type.DEDENT) && !check(Type.EOF)) {
            if (check(Type.NEWLINE)) { p++; continue; }
            if (matchIdent("for")) parseFor(body);
            else body.add(parseStmt());
        }
        return body;
    }

    private Ast.Stmt parseStmt() {
        if (matchIdent("set")) {
            return parseSet();
        }
        if (matchIdent("print")) {
            expect(Type.COLON);
            Ast.Expr expr = parseExpr();
            expect(Type.NEWLINE);
            return new Ast.PrintStmt(expr);
        }
        if (matchIdent("return")) {
            expect(Type.COLON);
            Ast.Expr expr = parseExpr();
            expect(Type.NEWLINE);
            return new Ast.ReturnStmt(expr);
        }
        if (matchIdent("call")) {
            expect(Type.COLON);
            Ast.Expr expr = parseExpr();
            expect(Type.NEWLINE);
            if (!(expr instanceof Ast.CallExpr) && !(expr instanceof Ast.MethodCall)) {
                throw err("'call:' expects a function or method call expression");
            }
            return new Ast.CallStmt(expr);
        }
        if (matchIdent("if")) {
            return parseIf();
        }
        if (matchIdent("while")) {
            return parseWhile();
        }
        if (matchIdent("break")) return loopExit("break", new Ast.BreakStmt());
        if (matchIdent("continue")) return loopExit("continue", new Ast.ContinueStmt());
        if (matchIdent("switch")) {
            return parseSwitch();
        }
        if (matchIdent("try")) {
            return parseTry();
        }
        if (matchIdent("throw")) {
            expect(Type.COLON);
            Ast.Expr value = parseExpr();
            expect(Type.NEWLINE);
            return new Ast.ThrowStmt(value);
        }
        if (matchIdent("save")) {
            String model = expect(Type.IDENT).text;
            expect(Type.COLON);
            Ast.Expr record = parseExpr();
            expect(Type.NEWLINE);
            return new Ast.SaveStmt(model, record);
        }
        if (matchIdent("delete")) {
            String model = expect(Type.IDENT).text;
            Ast.Expr where = null;
            if (matchIdent("where")) where = parseExpr();
            expect(Type.NEWLINE);
            return new Ast.DeleteStmt(model, where);
        }
        if (matchIdent("route")) {
            String spec = expect(Type.STRING).text;
            List<Ast.Stmt> body = parseBlockHeaderless();
            return new Ast.RouteStmt(spec, body);
        }
        if (matchIdent("respond")) {
            expect(Type.COLON);
            Ast.Expr value = parseExpr();
            expect(Type.NEWLINE);
            return new Ast.RespondStmt(value);
        }
        if (matchIdent("serve")) {
            expect(Type.COLON);
            Ast.Expr port = parseExpr();
            expect(Type.NEWLINE);
            return new Ast.ServeStmt(port);
        }
        throw err("Expected statement (set/print/if/while/switch/save/delete/return/call), got "
                + peek().type + (peek().type == Type.IDENT ? "(" + peek().text + ")" : ""));
    }

    private Ast.Stmt parseSet() {
        Lexer.Token nameToken = expect(Type.IDENT);
        String name = nameToken.text;

        // Field assignment: set a.b.c: value
        if (check(Type.DOT)) {
            Ast.Expr target = new Ast.Var(name);
            expect(Type.DOT);
            String field = expect(Type.IDENT).text;
            while (check(Type.DOT)) {
                expect(Type.DOT);
                target = new Ast.FieldAccess(target, field);
                field = expect(Type.IDENT).text;
            }
            expect(Type.COLON);
            Ast.Expr value = parseExpr();
            expect(Type.NEWLINE);
            return new Ast.SetFieldStmt(target, field, value);
        }

        // Indexed assignment: set name[idx]: value
        if (match(Type.LBRACKET)) {
            Ast.Expr index = parseExpr();
            expect(Type.RBRACKET);
            expect(Type.COLON);
            Ast.Expr value = parseExpr();
            expect(Type.NEWLINE);
            return new Ast.SetIndexStmt(name, index, value);
        }

        // Plain or typed assignment: set name [type]: value
        String typeName = null;
        if (check(Type.IDENT)) {
            typeName = expect(Type.IDENT).text;
        }
        expect(Type.COLON);
        Ast.Expr value = parseExpr();
        expect(Type.NEWLINE);
        return new Ast.SetStmt(name, typeName, value, Ast.SourceSpan.from(nameToken));
    }

    // try: <block> [catch <name>: <block>] [finally: <block>]
    private Ast.Stmt parseTry() {
        List<Ast.Stmt> tryBody = parseBlockHeaderless();
        String name = null;
        List<Ast.Stmt> catchBody = null;
        if (matchIdent("catch")) {
            name = expect(Type.IDENT).text;
            catchBody = parseBlockHeaderless();
        }
        List<Ast.Stmt> finallyBody = null;
        if (matchIdent("finally")) finallyBody = parseBlockHeaderless();
        if (catchBody == null && finallyBody == null)
            throw err("'try:' requires 'catch <name>:' and/or 'finally:'");
        return new Ast.TryStmt(tryBody, name, catchBody, finallyBody);
    }

    private Ast.IfStmt parseIf() {
        expect(Type.COLON);
        Ast.Expr cond = parseExpr();
        expect(Type.NEWLINE);
        expect(Type.INDENT);
        List<Ast.Stmt> thenBody = parseStmtsUntilDedent();
        expect(Type.DEDENT);

        List<Ast.Stmt> elseBody = null;
        if (matchIdent("else")) {
            // else if ...
            if (matchIdent("if")) {
                elseBody = new ArrayList<>();
                elseBody.add(parseIf());
            } else {
                expect(Type.COLON);
                expect(Type.NEWLINE);
                expect(Type.INDENT);
                elseBody = parseStmtsUntilDedent();
                expect(Type.DEDENT);
            }
        }
        return new Ast.IfStmt(cond, thenBody, elseBody);
    }

    private Ast.Stmt loopExit(String keyword, Ast.Stmt statement) {
        if (loopDepth == 0) throw err("'" + keyword + "' is only allowed inside a loop");
        expect(Type.NEWLINE);
        return statement;
    }

    // for item in array: — expands to an indexed while over one evaluation of
    // the array, so every backend shares the same semantics. The index moves
    // before the body runs, which keeps `continue` correct.
    private void parseFor(List<Ast.Stmt> target) {
        Lexer.Token item = expect(Type.IDENT);
        if (!matchIdent("in")) throw err("Expected 'in' after the loop variable");
        Ast.Expr source = parseExpr();
        String suffix = "_" + item.line + "_" + (forSerial++);
        String list = "__for_list" + suffix, index = "__for_index" + suffix;
        Ast.SourceSpan span = Ast.SourceSpan.from(item);
        target.add(new Ast.SetStmt(list, null, source, span));
        target.add(new Ast.SetStmt(index, null, new Ast.IntLit(0), span));
        List<Ast.Stmt> body = new ArrayList<>();
        body.add(new Ast.SetStmt(item.text, null,
                new Ast.IndexExpr(new Ast.Var(list), new Ast.Var(index)), span));
        body.add(new Ast.SetStmt(index, null,
                new Ast.BinOp("+", new Ast.Var(index), new Ast.IntLit(1), span), span));
        loopDepth++;
        body.addAll(parseBlockHeaderless());
        loopDepth--;
        target.add(new Ast.WhileStmt(new Ast.Compare("<", new Ast.Var(index),
                new Ast.CallExpr("len", List.of(new Ast.Var(list)), span)), body));
    }

    private Ast.WhileStmt parseWhile() {
        expect(Type.COLON);
        Ast.Expr cond = parseExpr();
        expect(Type.NEWLINE);
        expect(Type.INDENT);
        loopDepth++;
        List<Ast.Stmt> body = parseStmtsUntilDedent();
        loopDepth--;
        expect(Type.DEDENT);
        return new Ast.WhileStmt(cond, body);
    }

    // switch: subject
    //   case v[, v2]:
    //     body
    //   default:
    //     body
    private Ast.SwitchStmt parseSwitch() {
        expect(Type.COLON);
        Ast.Expr subject = parseExpr();
        expect(Type.NEWLINE);
        expect(Type.INDENT);

        List<Ast.CaseClause> cases = new ArrayList<>();
        List<Ast.Stmt> defaultBody = null;
        while (!check(Type.DEDENT) && !check(Type.EOF)) {
            if (check(Type.NEWLINE)) { p++; continue; }
            if (matchIdent("case")) {
                List<Ast.Expr> values = new ArrayList<>();
                values.add(parseExpr());
                while (match(Type.COMMA)) values.add(parseExpr());
                List<Ast.Stmt> body = parseBlockAfterColon();
                cases.add(new Ast.CaseClause(values, body));
            } else if (matchIdent("default")) {
                if (defaultBody != null) throw err("switch has more than one 'default'");
                defaultBody = parseBlockAfterColon();
            } else {
                throw err("switch body expects 'case' or 'default', got "
                        + peek().type + (peek().type == Type.IDENT ? "(" + peek().text + ")" : ""));
            }
        }
        expect(Type.DEDENT);
        return new Ast.SwitchStmt(subject, cases, defaultBody);
    }

    /** Parses ": NEWLINE INDENT stmts DEDENT" where the ':' has not yet been consumed. */
    private List<Ast.Stmt> parseBlockAfterColon() {
        expect(Type.COLON);
        expect(Type.NEWLINE);
        expect(Type.INDENT);
        List<Ast.Stmt> body = parseStmtsUntilDedent();
        expect(Type.DEDENT);
        return body;
    }

    // expr        := and ("or" and)*
    // and         := not ("and" not)*
    // not         := "not" not | comparison
    // comparison  := add ((== | != | < | > | <= | >=) add)*
    // add         := mul (( + | - ) mul)*
    // mul         := unary (( * | / ) unary)*
    // unary       := "-" unary | postfix
    // postfix     := primary ( "[" expr "]" | "." ident ["(" args ")"] )*
    // primary     := INT | STRING | array | "(" expr ")" | "new" ident "(" args ")"
    //               | IDENT [ "(" args ")" ]

    private Ast.Expr parseExpr() {
        Ast.Expr left = parseAnd();
        while (matchIdent("or")) left = new Ast.Logic("or", left, parseAnd());
        return left;
    }

    private Ast.Expr parseAnd() {
        Ast.Expr left = parseNot();
        while (matchIdent("and")) left = new Ast.Logic("and", left, parseNot());
        return left;
    }

    private Ast.Expr parseNot() {
        // `not` stays usable as an ordinary name unless an operand follows it.
        if (check(Type.IDENT) && peek().text.equals("not")) {
            Type next = t.get(p + 1).type;
            if (next == Type.IDENT || next == Type.INT || next == Type.FLOAT
                    || next == Type.STRING || next == Type.LPAREN) {
                p++;
                return new Ast.Logic("not", parseNot(), null);
            }
        }
        return parseComparison();
    }

    private Ast.Expr parseComparison() {
        Ast.Expr left = parseAdd();
        while (checkAny(Type.EQ_EQ, Type.NEQ, Type.LT, Type.GT, Type.LE, Type.GE)) {
            String op = peek().text;
            p++;
            Ast.Expr right = parseAdd();
            left = new Ast.Compare(op, left, right);
        }
        return left;
    }

    private Ast.Expr parseAdd() {
        Ast.Expr left = parseMul();
        while (check(Type.PLUS) || check(Type.MINUS)) {
            Lexer.Token op = peek();
            p++;
            Ast.Expr right = parseMul();
            left = new Ast.BinOp(op.text, left, right, Ast.SourceSpan.from(op));
        }
        return left;
    }

    private Ast.Expr parseUnary() {
        if (!check(Type.MINUS)) return parsePostfix();
        Lexer.Token op = expect(Type.MINUS);
        Ast.Expr value = parseUnary();
        if (value instanceof Ast.IntLit i) return new Ast.IntLit(-i.value);
        if (value instanceof Ast.FloatLit f) return new Ast.FloatLit(-f.value);
        return new Ast.BinOp("-", new Ast.IntLit(0), value, Ast.SourceSpan.from(op));
    }

    private Ast.Expr parseMul() {
        Ast.Expr left = parseUnary();
        while (check(Type.STAR) || check(Type.SLASH)) {
            Lexer.Token op = peek();
            p++;
            Ast.Expr right = parseUnary();
            left = new Ast.BinOp(op.text, left, right, Ast.SourceSpan.from(op));
        }
        return left;
    }

    private Ast.Expr parsePostfix() {
        Ast.Expr expr = parsePrimary();
        while (true) {
            if (match(Type.LBRACKET)) {
                Ast.Expr index = parseExpr();
                expect(Type.RBRACKET);
                expr = new Ast.IndexExpr(expr, index);
            } else if (match(Type.DOT)) {
                Lexer.Token member = expect(Type.IDENT);
                if (match(Type.LPAREN)) {
                    List<Ast.Expr> args = parseArgs();
                    expr = new Ast.MethodCall(expr, member.text, args, Ast.SourceSpan.from(member));
                } else {
                    expr = new Ast.FieldAccess(expr, member.text);
                }
            } else {
                break;
            }
        }
        return expr;
    }

    private List<Ast.Expr> parseArgs() {
        List<Ast.Expr> args = new ArrayList<>();
        if (!check(Type.RPAREN)) {
            args.add(parseExpr());
            while (match(Type.COMMA)) args.add(parseExpr());
        }
        expect(Type.RPAREN);
        return args;
    }

    private Ast.Expr parsePrimary() {
        if (check(Type.FLOAT)) {
            double v = Double.parseDouble(expect(Type.FLOAT).text);
            return new Ast.FloatLit(v);
        }
        if (check(Type.INT)) {
            int v = Integer.parseInt(expect(Type.INT).text);
            return new Ast.IntLit(v);
        }
        if (check(Type.STRING)) {
            return new Ast.StringLit(expect(Type.STRING).text);
        }
        if (match(Type.LBRACKET)) {
            List<Ast.Expr> elements = new ArrayList<>();
            if (!check(Type.RBRACKET)) {
                elements.add(parseExpr());
                while (match(Type.COMMA)) elements.add(parseExpr());
            }
            expect(Type.RBRACKET);
            return new Ast.ArrayLit(elements);
        }
        if (match(Type.LPAREN)) {
            Ast.Expr inner = parseExpr();
            expect(Type.RPAREN);
            return inner;
        }
        if (match(Type.LBRACE)) {
            List<String> keys = new ArrayList<>();
            List<Ast.Expr> values = new ArrayList<>();
            // Dictionary/object literals may span multiple lines, so newlines
            // after '{', around entries and before '}' are ignored.
            consumeNewlines();
            if (!check(Type.RBRACE)) {
                do {
                    consumeNewlines();
                    // Keys may be bare identifiers (object style) or quoted
                    // strings, which allows spaces and punctuation in dict keys.
                    keys.add(check(Type.STRING) ? expect(Type.STRING).text : expect(Type.IDENT).text);
                    expect(Type.COLON);
                    values.add(parseExpr());
                    consumeNewlines();
                } while (match(Type.COMMA));
                consumeNewlines();
            }
            expect(Type.RBRACE);
            return new Ast.MapLit(keys, values);
        }
        if (matchIdent("true"))  return new Ast.BoolLit(true);
        if (matchIdent("false")) return new Ast.BoolLit(false);
        if (matchIdent("new")) {
            String className = expect(Type.IDENT).text;
            expect(Type.LPAREN);
            List<Ast.Expr> args = parseArgs();
            return new Ast.NewExpr(className, args);
        }
        if (matchIdent("find")) {
            String model = expect(Type.IDENT).text;
            Ast.Expr where = null;
            if (matchIdent("where")) where = parseExpr();
            return new Ast.FindExpr(model, where);
        }
        if (check(Type.IDENT)) {
            Lexer.Token name = expect(Type.IDENT);
            if (match(Type.LPAREN)) {
                List<Ast.Expr> args = parseArgs();
                return new Ast.CallExpr(name.text, args, Ast.SourceSpan.from(name));
            }
            return new Ast.Var(name.text);
        }
        throw err("Expected expression");
    }

    // helpers
    private void consumeNewlines() {
        while (check(Type.NEWLINE)) p++;
    }

    private boolean matchIdent(String s) {
        if (check(Type.IDENT) && peek().text.equals(s)) { p++; return true; }
        return false;
    }

    private boolean match(Type type) {
        if (check(type)) { p++; return true; }
        return false;
    }

    private Lexer.Token expect(Type type) {
        if (!check(type)) throw err("Expected " + type + ", got " + peek().type
                + (peek().type == Type.IDENT ? "(" + peek().text + ")" : ""));
        return t.get(p++);
    }

    private boolean check(Type type) { return peek().type == type; }

    private boolean checkAny(Type... types) {
        for (Type ty : types) if (peek().type == ty) return true;
        return false;
    }

    private Lexer.Token peek() { return t.get(p); }

    private RuntimeException err(String msg) {
        int line = peek().line;
        return new RuntimeException("Parser error at line " + line + ": " + msg);
    }
}
