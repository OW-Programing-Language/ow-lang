package dev.oreo;

import java.util.*;

final class NativeObjectTypes {
    final Map<String,NativeObjectShape> shapes;
    final Map<String,Ast.FnDecl> functions = new HashMap<>();

    NativeObjectTypes(Map<String,NativeObjectShape> shapes, Map<String,Ast.ClassDecl> all,
                      List<Ast.FnDecl> declarations) {
        this.shapes = shapes;
        int tag = 1;
        for (NativeObjectShape s : shapes.values()) {
            s.tag = tag++;
            Ast.ClassDecl c = all.get(s.decl.name);
            while (!c.supers.isEmpty()) {
                String parent = c.supers.get(0);
                s.ancestors.add(parent);
                c = all.get(parent);
            }
            for (Ast.MethodDecl m : s.methods.values()) {
                for (String t : m.paramTypes) validate(t);
                if (!m.name.equals("new")) validate(m.returnType);
            }
        }
        for (Ast.FnDecl f : declarations) functions.put(f.name,f);
    }

    void validate(String type) {
        if (!Set.of("int","float","string").contains(type) && !shapes.containsKey(type))
            throw new RuntimeException("Unsupported native method type: " + type);
    }

    String abi(String type) {
        return shapes.containsKey(type) ? "array" : type;
    }

    List<String> abi(List<String> types) {
        return types.stream().map(this::abi).toList();
    }
}
