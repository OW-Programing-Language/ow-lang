package dev.oreo;

import java.util.*;

final class NativeObjectLowerer {
    static Ast.Program lower(Ast.Program program) {
        Map<String,NativeObjectShape> shapes = new LinkedHashMap<>();
        List<Ast.ClassDecl> remaining = new ArrayList<>();
        Map<String,Ast.ClassDecl> all = new LinkedHashMap<>();
        for (Ast.ClassDecl c : program.classes) all.put(c.name,c);
        for (Ast.ClassDecl c : program.classes) {
            if (!c.annotations.contains("Native")) remaining.add(c);
            else if (shapes.putIfAbsent(c.name,new NativeObjectShape(NativeInheritance.flatten(c,all,new HashSet<>()))) != null)
                throw new RuntimeException("Duplicate native class: " + c.name);
        }
        if (shapes.isEmpty()) return program;
        List<Ast.FnDecl> functions = new ArrayList<>();
        for (Ast.FnDecl fn : program.functions) {
            if (fn.name.startsWith("__ow_obj_"))
                throw new RuntimeException("Reserved native object symbol: " + fn.name);
            if (shapes.containsKey(fn.returnType) || fn.paramTypes.stream().anyMatch(shapes::containsKey))
                throw new RuntimeException("Native object parameters/results are not supported yet");
            NativeObjectRewriter rewriter = new NativeObjectRewriter(shapes,fn.params,null,false);
            functions.add(new Ast.FnDecl(fn.name,fn.params,rewriter.block(fn.body,true),
                    fn.annotations,fn.paramTypes,fn.returnType));
        }
        for (NativeObjectShape shape : shapes.values())
            functions.addAll(NativeObjectFunctions.generate(shapes,shape));
        NativeObjectRewriter main = new NativeObjectRewriter(shapes,List.of(),null,false);
        return new Ast.Program(program.imports,functions,program.enums,program.interfaces,
                remaining,program.models,program.moduleTypes,program.modules,program.functors,
                program.functorTypes,program.moduleAliases,main.block(program.mainBody,true));
    }
}
