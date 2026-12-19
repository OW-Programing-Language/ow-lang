package dev.oreo;

import java.util.*;

final class NativeObjectLowerer {
    static Ast.Program lower(Ast.Program program) {
        Map<String,NativeObjectShape> shapes = new LinkedHashMap<>();
        List<Ast.ClassDecl> remaining = new ArrayList<>();
        Map<String,Ast.ClassDecl> all = new LinkedHashMap<>();
        for (Ast.ClassDecl c : program.classes) all.put(c.name,c);
        Set<String> interfaces = new HashSet<>();
        for (Ast.InterfaceDecl i : program.interfaces) interfaces.add(i.name);
        for (Ast.ClassDecl c : program.classes) {
            if (!c.annotations.contains("Native")) remaining.add(c);
            else if (shapes.putIfAbsent(c.name,new NativeObjectShape(NativeInheritance.flatten(c,all,interfaces,new HashSet<>()))) != null)
                throw new RuntimeException("Duplicate native class: " + c.name);
        }
        if (shapes.isEmpty()) return program;
        NativeInterfaces.add(shapes,program.interfaces,all);
        NativeObjectTypes types = new NativeObjectTypes(shapes,all,program.functions);
        List<Ast.FnDecl> functions = new ArrayList<>();
        for (Ast.FnDecl fn : program.functions) {
            if (fn.name.startsWith("__ow_obj_"))
                throw new RuntimeException("Reserved native object symbol: " + fn.name);
            NativeObjectRewriter rewriter = new NativeObjectRewriter(types,fn.params,fn.paramTypes,null,false,fn.returnType);
            functions.add(new Ast.FnDecl(fn.name,fn.params,rewriter.block(fn.body,true),
                    fn.annotations,types.abi(fn.paramTypes),types.abi(fn.returnType)));
        }
        for (NativeObjectShape shape : shapes.values())
            functions.addAll(NativeObjectFunctions.generate(types,shape));
        NativeObjectRewriter main = new NativeObjectRewriter(types,List.of(),List.of(),null,false,"int");
        return new Ast.Program(program.imports,functions,program.enums,program.interfaces,
                remaining,program.models,program.moduleTypes,program.modules,program.functors,
                program.functorTypes,program.moduleAliases,main.block(program.mainBody,true)).withGlobals(program.globals);
    }
}
