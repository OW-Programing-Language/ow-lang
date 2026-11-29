package dev.oreo;

import java.util.*;

final class NativeObjectShape {
    final Ast.ClassDecl decl;
    int tag;
    boolean contract;
    final Set<String> ancestors = new LinkedHashSet<>();

    boolean accepts(NativeObjectShape other) {
        return other != null && (other == this || other.ancestors.contains(decl.name));
    }

    String dispatch(String method) { return "__ow_obj_dispatch_" + symbol(method); }
    final Map<String,Integer> fields = new LinkedHashMap<>();
    final Map<String,Ast.MethodDecl> methods = new LinkedHashMap<>();

    NativeObjectShape(Ast.ClassDecl decl) {
        this.decl = decl;
        if (!decl.annotations.equals(List.of("Native")) || !decl.supers.isEmpty())
            throw error("native classes cannot use inheritance or stereotypes");
        for (Ast.FieldDecl field : decl.fields) {
            if (field.typeName == null || field.isPrivate || field.injected)
                throw error("native fields require explicit public types");
            if (fields.putIfAbsent(field.name, fields.size()+1) != null)
                throw error("duplicate field " + field.name);
        }
        for (Ast.MethodDecl method : decl.methods) {
            if (method.isPrivate || !method.annotations.isEmpty() ||
                    method.params.contains("this") ||
                    method.paramTypes.stream().anyMatch(Objects::isNull) ||
                    (!method.name.equals("new") && method.returnType == null) ||
                    (method.name.equals("new") && method.returnType != null))
                throw error("native methods require explicit public signatures; new has no result");
            if (methods.putIfAbsent(method.name, method) != null)
                throw error("duplicate method " + method.name);
        }
    }

    int field(String name) {
        Integer index = fields.get(name);
        if (index == null) throw error("unknown field " + name);
        return index;
    }

    Ast.FieldDecl fieldDecl(String name) {
        field(name);
        return decl.fields.stream().filter(f -> f.name.equals(name)).findFirst().orElseThrow();
    }

    String symbol(String method) {
        return "__ow_obj_" + decl.name.length() + "_" + decl.name + "_" + method.length() + "_" + method;
    }

    RuntimeException error(String message) {
        return new RuntimeException("LLVM native object " + decl.name + ": " + message);
    }
}
