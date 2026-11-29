package dev.oreo;

import java.util.*;

final class NativeObjectShape {
    final Ast.ClassDecl decl;
    final Map<String,Integer> fields = new LinkedHashMap<>();
    final Map<String,Ast.MethodDecl> methods = new LinkedHashMap<>();

    NativeObjectShape(Ast.ClassDecl decl) {
        this.decl = decl;
        if (!decl.annotations.equals(List.of("Native")) || !decl.supers.isEmpty())
            throw error("native classes cannot use inheritance or stereotypes");
        for (Ast.FieldDecl field : decl.fields) {
            if (!"int".equals(field.typeName) || field.isPrivate || field.injected ||
                (field.defaultValue != null && !(field.defaultValue instanceof Ast.IntLit)))
                throw error("native fields must be public int with optional literal default");
            if (fields.putIfAbsent(field.name, fields.size()) != null)
                throw error("duplicate field " + field.name);
        }
        for (Ast.MethodDecl method : decl.methods) {
            if (method.isPrivate || !method.annotations.isEmpty() ||
                    method.params.contains("this") ||
                    method.paramTypes.stream().anyMatch(t -> !"int".equals(t)) ||
                    (!method.name.equals("new") && !"int".equals(method.returnType)) ||
                    (method.name.equals("new") && method.returnType != null))
                throw error("native methods require public int signatures; new has no result");
            if (methods.putIfAbsent(method.name, method) != null)
                throw error("duplicate method " + method.name);
        }
    }

    int field(String name) {
        Integer index = fields.get(name);
        if (index == null) throw error("unknown field " + name);
        return index;
    }

    String symbol(String method) {
        return "__ow_obj_" + decl.name.length() + "_" + decl.name + "_" + method;
    }

    RuntimeException error(String message) {
        return new RuntimeException("LLVM native object " + decl.name + ": " + message);
    }
}
