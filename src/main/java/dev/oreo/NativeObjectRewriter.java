package dev.oreo;

import java.util.*;

final class NativeObjectRewriter {
    final Map<String,NativeObjectShape> shapes;
    final Map<String,NativeObjectShape> objects = new HashMap<>();
    final Set<String> scalars = new HashSet<>();
    final boolean constructor;

    NativeObjectRewriter(Map<String,NativeObjectShape> shapes, List<String> params,
                         NativeObjectShape self, boolean constructor) {
        this.shapes = shapes;
        this.scalars.addAll(params);
        this.constructor = constructor;
        if (self != null) objects.put("this",self);
    }

    private RuntimeException error(String detail) {
        return new RuntimeException("LLVM native object: " + detail);
    }

    private String receiver(Ast.Expr target) {
        if (target instanceof Ast.Var v && objects.containsKey(v.name)) return v.name;
        throw error("object receiver must be a known local");
    }

    private List<Ast.Expr> scalarArgs(List<Ast.Expr> args) {
        return args.stream().map(this::scalar).toList();
    }

    private NativeObjectShape objectType(Ast.Expr value) {
        if (value instanceof Ast.NewExpr n) {
            NativeObjectShape shape = shapes.get(n.className);
            if (shape == null) throw error("class is not @Native: " + n.className);
            return shape;
        }
        if (value instanceof Ast.Var v) return objects.get(v.name);
        return null;
    }
}
