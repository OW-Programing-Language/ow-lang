package dev.oreo;

import java.util.*;

final class NativeInterfaces {
    static void add(Map<String,NativeObjectShape> shapes,List<Ast.InterfaceDecl> declarations,
                    Map<String,Ast.ClassDecl> classes) {
        Set<String> used = new HashSet<>();
        for (Ast.ClassDecl c : classes.values())
            if (c.annotations.contains("Native")) used.addAll(c.supers);
        for (Ast.InterfaceDecl i : declarations) {
            if (!used.contains(i.name)) continue;
            List<Ast.MethodDecl> methods = new ArrayList<>();
            for (Ast.MethodSig m : i.methods) {
                if (m.name.equals("new")) throw new RuntimeException("Native interface cannot declare new");
                methods.add(new Ast.MethodDecl(m.name,false,m.params,m.paramTypes,m.returnType,List.of()));
            }
            NativeObjectShape s = new NativeObjectShape(new Ast.ClassDecl(i.name,List.of(),
                    List.of(),methods,List.of("Native")));
            s.contract = true;
            if (shapes.putIfAbsent(i.name,s) != null)
                throw new RuntimeException("Duplicate native nominal type: " + i.name);
        }
    }

    static void check(NativeObjectShape shape,Map<String,NativeObjectShape> shapes) {
        if (shape.contract) return;
        for (String name : shape.ancestors) {
            NativeObjectShape contract = shapes.get(name);
            if (contract == null || !contract.contract) continue;
            for (Ast.MethodDecl expected : contract.methods.values()) {
                Ast.MethodDecl actual = shape.methods.get(expected.name);
                if (actual == null || actual.isPrivate ||
                        !actual.paramTypes.equals(expected.paramTypes) ||
                        !Objects.equals(actual.returnType,expected.returnType))
                    throw shape.error("does not implement " + name + "." + expected.name);
            }
        }
    }
}
