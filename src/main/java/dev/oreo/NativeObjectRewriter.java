package dev.oreo;

import java.util.*;

final class NativeObjectRewriter {
    final Map<String,NativeObjectShape> shapes;
    final Map<String,NativeObjectShape> objects = new HashMap<>();
    final Set<String> scalars = new HashSet<>();
    final boolean constructor;
    final NativeObjectTypes types;
    final String resultType;

    NativeObjectRewriter(NativeObjectTypes types, List<String> params, List<String> paramTypes,
                         NativeObjectShape self, boolean constructor, String resultType) {
        this.types = types;
        this.shapes = types.shapes;
        this.resultType = resultType;
        for (int i=0;i<params.size();i++) {
            NativeObjectShape shape = shapes.get(paramTypes.get(i));
            if (shape == null) scalars.add(params.get(i));
            else objects.put(params.get(i),shape);
        }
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
        if (value instanceof Ast.CallExpr call) {
            Ast.FnDecl fn = types.functions.get(call.name);
            if (fn != null) return shapes.get(fn.returnType);
        }
        if (value instanceof Ast.MethodCall m) {
            Ast.MethodDecl method = objects.get(receiver(m.target)).methods.get(m.method);
            if (method != null) return shapes.get(method.returnType);
        }
        return null;
    }

    private Ast.Expr typed(Ast.Expr e, String type) {
        NativeObjectShape expected = shapes.get(type);
        if (expected == null) return scalar(e);
        if (!expected.accepts(objectType(e))) throw error("incompatible reference for " + type);
        if (e instanceof Ast.NewExpr n) {
            NativeObjectShape actual = shapes.get(n.className);
            Ast.MethodDecl init = actual.methods.get("new");
            return new Ast.CallExpr(actual.symbol("new"),typedArgs(n.args,init == null ? List.of() : init.paramTypes));
        }
        if (e instanceof Ast.CallExpr call) return functionCall(call);
        if (e instanceof Ast.MethodCall method) return methodCall(method);
        return e;
    }

    private List<Ast.Expr> typedArgs(List<Ast.Expr> args,List<String> signature) {
        if (args.size() != signature.size()) throw error("incorrect argument count");
        List<Ast.Expr> result = new ArrayList<>();
        for (int i=0;i<args.size();i++) result.add(typed(args.get(i),signature.get(i)));
        return result;
    }

    private Ast.Expr functionCall(Ast.CallExpr c) {
        if (c.name.startsWith("__ow_obj_")) throw error("raw native object ABI is forbidden");
        Ast.FnDecl fn = types.functions.get(c.name);
        return new Ast.CallExpr(c.name,fn == null ? scalarArgs(c.args) : typedArgs(c.args,fn.paramTypes),c.span);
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
        if (e instanceof Ast.CallExpr c) return functionCall(c);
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

    private Ast.Stmt assignment(Ast.SetStmt s, boolean root) {
        if (s.name.equals("this")) throw error("cannot rebind this");
        NativeObjectShape shape = objectType(s.value);
        if (shape == null) {
            if (objects.containsKey(s.name) || shapes.containsKey(s.typeName))
                throw error("object binding requires same-class reference");
            scalars.add(s.name);
            return new Ast.SetStmt(s.name,s.typeName,scalar(s.value),s.span);
        }
        if (scalars.contains(s.name) || (objects.containsKey(s.name) && objects.get(s.name) != shape))
            throw error("object binding cannot change type: " + s.name);
        if (!root && !objects.containsKey(s.name))
            throw error("declare native object locals outside control-flow blocks");
        if (s.typeName != null && !s.typeName.equals(shape.decl.name))
            throw error("object binding has incompatible declared type");
        Ast.Expr value = s.value;
        if (s.value instanceof Ast.NewExpr n)
            value = new Ast.CallExpr(shape.symbol("new"),scalarArgs(n.args));
        objects.put(s.name,shape);
        return new Ast.SetStmt(s.name,"array",value,s.span);
    }

    List<Ast.Stmt> block(List<Ast.Stmt> source, boolean root) {
        if (source == null) return null;
        List<Ast.Stmt> result = new ArrayList<>();
        for (Ast.Stmt s : source) result.add(statement(s,root));
        return result;
    }

    private Ast.Stmt statement(Ast.Stmt s, boolean root) {
        if (s instanceof Ast.SetStmt a) return assignment(a,root);
        if (s instanceof Ast.SetFieldStmt f) {
            String name = receiver(f.target);
            return new Ast.SetIndexStmt(name,new Ast.IntLit(objects.get(name).field(f.field)),scalar(f.value));
        }
        if (s instanceof Ast.SetIndexStmt i) {
            if (objects.containsKey(i.name)) throw error("raw object indexing is forbidden");
            return new Ast.SetIndexStmt(i.name,scalar(i.index),scalar(i.value));
        }
        if (s instanceof Ast.IfStmt i)
            return new Ast.IfStmt(scalar(i.condition),block(i.thenBody,false),block(i.elseBody,false));
        if (s instanceof Ast.WhileStmt w)
            return new Ast.WhileStmt(scalar(w.condition),block(w.body,false));
        if (s instanceof Ast.PrintStmt p) return new Ast.PrintStmt(scalar(p.value));
        if (s instanceof Ast.CallStmt c) return new Ast.CallStmt(scalar(c.call));
        if (s instanceof Ast.ReturnStmt r) {
            if (constructor) throw error("native constructors cannot explicitly return");
            return new Ast.ReturnStmt(scalar(r.value));
        }
        throw error("unsupported statement " + s.getClass().getSimpleName());
    }
}
