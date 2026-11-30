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
            if (!s.contract) {
                s.tag = tag++;
                collectAncestors(s,all.get(s.decl.name),all);
            }
            for (Ast.FieldDecl f : s.decl.fields) {
                validate(f.typeName);
                if (f.defaultValue == null) continue;
                boolean valid = switch (f.typeName) {
                    case "int" -> f.defaultValue instanceof Ast.IntLit;
                    case "float" -> f.defaultValue instanceof Ast.FloatLit;
                    case "string" -> f.defaultValue instanceof Ast.StringLit;
                    default -> false;
                };
                if (!valid) throw s.error("field defaults must be matching scalar literals: " + f.name);
            }
            for (Ast.MethodDecl m : s.methods.values()) {
                for (String t : m.paramTypes) validate(t);
                if (!m.name.equals("new")) validate(m.returnType);
            }
        }
        for (NativeObjectShape s : shapes.values()) NativeInterfaces.check(s,shapes);
        for (Ast.FnDecl f : declarations) functions.put(f.name,f);
    }

    private void collectAncestors(NativeObjectShape shape,Ast.ClassDecl c,Map<String,Ast.ClassDecl> all) {
        for (String parent : c.supers)
            if (shape.ancestors.add(parent) && all.containsKey(parent))
                collectAncestors(shape,all.get(parent),all);
    }

    void validate(String type) {
        if (!Set.of("int","float","string").contains(type) && !shapes.containsKey(type))
            throw new RuntimeException("Unsupported native method type: " + type);
    }

    String abi(String type) {
        return shapes.containsKey(type) ? "mixed_map" : type;
    }

    String fieldKind(String type) {
        return shapes.containsKey(type) ? "ref" : type;
    }

    List<String> abi(List<String> types) {
        return types.stream().map(this::abi).toList();
    }
}
