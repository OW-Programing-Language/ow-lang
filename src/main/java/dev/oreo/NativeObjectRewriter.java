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

    Ast.Expr scalar(Ast.Expr e) {
        if (objectType(e) != null) throw error("object references cannot escape as scalar values");
        if (e instanceof Ast.FieldAccess f) {
            String name = receiver(f.target);
            return new Ast.IndexExpr(new Ast.Var(name),new Ast.IntLit(objects.get(name).field(f.field)));
        }
        if (e instanceof Ast.MethodCall m) {
            String name = receiver(m.target);
            NativeObjectShape shape = objects.get(name);
            Ast.MethodDecl method = shape.methods.get(m.method);
            if (method == null || m.method.equals("new"))
                throw shape.error("unknown callable method " + m.method);
            List<Ast.Expr> args = new ArrayList<>();
            args.add(new Ast.Var(name));
            args.addAll(scalarArgs(m.args));
            return new Ast.CallExpr(shape.symbol(m.method),args);
        }
        if (e instanceof Ast.BinOp b)
            return new Ast.BinOp(b.op,scalar(b.left),scalar(b.right),b.span);
        if (e instanceof Ast.Compare c)
            return new Ast.Compare(c.op,scalar(c.left),scalar(c.right));
        if (e instanceof Ast.CallExpr c)
            return new Ast.CallExpr(c.name,scalarArgs(c.args),c.span);
        if (e instanceof Ast.IndexExpr i)
            return new Ast.IndexExpr(scalar(i.target),scalar(i.index));
        if (e instanceof Ast.ArrayLit a)
            return new Ast.ArrayLit(scalarArgs(a.elements));
        if (e instanceof Ast.MapLit m)
            return new Ast.MapLit(m.keys,scalarArgs(m.values));
        if (e instanceof Ast.Var || e instanceof Ast.IntLit ||
                e instanceof Ast.FloatLit || e instanceof Ast.StringLit || e instanceof Ast.BoolLit)
            return e;
        throw error("unsupported expression " + e.getClass().getSimpleName());
    }
}
