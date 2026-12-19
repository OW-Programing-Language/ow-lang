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

    private NativeObjectShape receiver(Ast.Expr target) {
        NativeObjectShape shape = objectType(target);
        if (shape == null) throw error("object receiver requires a native class reference");
        return shape;
    }

    private void access(Ast.Expr target,boolean privateMember,String name) {
        if (privateMember && (!(target instanceof Ast.Var v) || !v.name.equals("this")))
            throw error("private member requires this receiver: " + name);
    }

    private Ast.Expr fieldAccess(Ast.FieldAccess f) {
        NativeObjectShape shape = receiver(f.target);
        Ast.FieldDecl field = shape.fieldDecl(f.field);
        access(f.target,field.isPrivate,f.field);
        String kind = types.fieldKind(field.typeName);
        return new Ast.CallExpr("__ow_obj_builtin_get_"+kind,
            List.of(typed(f.target,shape.decl.name),new Ast.StringLit(f.field)));
    }

    private List<Ast.Expr> scalarArgs(List<Ast.Expr> args) {
        return args.stream().map(this::scalar).toList();
    }

    private NativeObjectShape objectType(Ast.Expr value) {
        if (value instanceof Ast.NewExpr n) {
            NativeObjectShape shape = shapes.get(n.className);
            if (shape == null || shape.contract) throw error("not a concrete @Native class: " + n.className);
            return shape;
        }
        if (value instanceof Ast.Var v) return objects.get(v.name);
        if (value instanceof Ast.CallExpr call) {
            if (call.name.equals("native_cast")) return castTarget(call);
            Ast.FnDecl fn = types.functions.get(call.name);
            if (fn != null) return shapes.get(fn.returnType);
        }
        if (value instanceof Ast.FieldAccess f) return shapes.get(receiver(f.target).fieldDecl(f.field).typeName);
        if (value instanceof Ast.MethodCall m) {
            Ast.MethodDecl method = receiver(m.target).methods.get(m.method);
            if (method != null) return shapes.get(method.returnType);
        }
        return null;
    }

    Ast.Expr typed(Ast.Expr e, String type) {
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
        if (e instanceof Ast.FieldAccess field) return fieldAccess(field);
        return e;
    }

    private List<Ast.Expr> typedArgs(List<Ast.Expr> args,List<String> signature) {
        if (args.size() != signature.size()) throw error("incorrect argument count");
        List<Ast.Expr> result = new ArrayList<>();
        for (int i=0;i<args.size();i++) result.add(typed(args.get(i),signature.get(i)));
        return result;
    }

    private NativeObjectShape castTarget(Ast.CallExpr c) {
        if (c.args.size() != 2 || !(c.args.get(1) instanceof Ast.StringLit name))
            throw error(c.name + " requires a reference and literal native type name");
        NativeObjectShape target = shapes.get(name.value);
        if (target == null) throw error("unknown native type " + name.value);
        return target;
    }

    private Ast.Expr functionCall(Ast.CallExpr c) {
        if (c.name.equals("native_cast") || c.name.equals("native_is")) {
            NativeObjectShape target = castTarget(c);
            NativeObjectShape source = receiver(c.args.get(0));
            String op = c.name.equals("native_cast") ? "cast" : "is";
            return new Ast.CallExpr(NativeObjectTypeChecks.symbol(target,op),
                List.of(typed(c.args.get(0),source.decl.name)));
        }
        if (c.name.startsWith("__ow_obj_")) throw error("raw native object ABI is forbidden");
        Ast.FnDecl fn = types.functions.get(c.name);
        return new Ast.CallExpr(c.name,fn == null ? scalarArgs(c.args) : typedArgs(c.args,fn.paramTypes),c.span);
    }

    Ast.Expr scalar(Ast.Expr e) {
        if (objectType(e) != null) throw error("object references cannot escape as scalar values");
        if (e instanceof Ast.FieldAccess f) return fieldAccess(f);
        if (e instanceof Ast.MethodCall m) return methodCall(m);
        if (e instanceof Ast.BinOp b)
            return new Ast.BinOp(b.op,scalar(b.left),scalar(b.right),b.span);
        if (e instanceof Ast.Compare c) {
            NativeObjectShape left = objectType(c.left), right = objectType(c.right);
            if (left != null || right != null) {
                if (left == null || right == null || !Set.of("==","!=").contains(c.op))
                    throw error("native reference comparison supports identity equality only");
                return new Ast.CallExpr("__ow_obj_builtin_"+(c.op.equals("==") ? "same" : "different"),
                    List.of(typed(c.left,left.decl.name),typed(c.right,right.decl.name)));
            }
            return new Ast.Compare(c.op,scalar(c.left),scalar(c.right));
        }
        if (e instanceof Ast.Logic l)
            return new Ast.Logic(l.op,scalar(l.left),l.right == null ? null : scalar(l.right));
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

    private Ast.Expr methodCall(Ast.MethodCall m) {
        NativeObjectShape shape = receiver(m.target);
        Ast.MethodDecl method = shape.methods.get(m.method);
        if (method == null || m.method.equals("new"))
            throw shape.error("unknown callable method " + m.method);
        access(m.target,method.isPrivate,m.method);
        List<Ast.Expr> args = new ArrayList<>();
        args.add(typed(m.target,shape.decl.name));
        args.addAll(typedArgs(m.args,method.paramTypes));
        return new Ast.CallExpr(shape.dispatch(m.method),args);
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
        NativeObjectShape expected = objects.get(s.name);
        if (expected == null) expected = s.typeName == null ? shape : shapes.get(s.typeName);
        if (scalars.contains(s.name) || expected == null || !expected.accepts(shape))
            throw error("incompatible object binding: " + s.name);
        if (!root && !objects.containsKey(s.name))
            throw error("declare native object locals outside control-flow blocks");
        if (s.typeName != null && !s.typeName.equals(expected.decl.name))
            throw error("object binding has incompatible declared type");
        Ast.Expr value = typed(s.value,expected.decl.name);
        objects.put(s.name,expected);
        return new Ast.SetStmt(s.name,"mixed_map",value,s.span);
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
            NativeObjectShape shape = receiver(f.target);
            Ast.FieldDecl field = shape.fieldDecl(f.field);
            access(f.target,field.isPrivate,f.field);
            String type = field.typeName;
            return new Ast.CallStmt(new Ast.CallExpr("__ow_obj_builtin_set_"+types.fieldKind(type),
                List.of(typed(f.target,shape.decl.name),new Ast.StringLit(f.field),typed(f.value,type))));
        }
        if (s instanceof Ast.SetIndexStmt i) {
            if (objects.containsKey(i.name)) throw error("raw object indexing is forbidden");
            return new Ast.SetIndexStmt(i.name,scalar(i.index),scalar(i.value));
        }
        if (s instanceof Ast.IfStmt i)
            return new Ast.IfStmt(scalar(i.condition),block(i.thenBody,false),block(i.elseBody,false));
        if (s instanceof Ast.WhileStmt w)
            return new Ast.WhileStmt(scalar(w.condition),block(w.body,false));
        if (s instanceof Ast.SwitchStmt w) {
            List<Ast.CaseClause> cases = new ArrayList<>();
            for (Ast.CaseClause c : w.cases)
                cases.add(new Ast.CaseClause(scalarArgs(c.values),block(c.body,false)));
            return new Ast.SwitchStmt(scalar(w.subject),cases,block(w.defaultBody,false));
        }
        if (s instanceof Ast.BreakStmt || s instanceof Ast.ContinueStmt) return s;
        if (s instanceof Ast.PrintStmt p) return new Ast.PrintStmt(scalar(p.value));
        if (s instanceof Ast.CallStmt c) {
            NativeObjectShape shape = objectType(c.call);
            return new Ast.CallStmt(shape == null ? scalar(c.call) : typed(c.call,shape.decl.name));
        }
        if (s instanceof Ast.ReturnStmt r) {
            if (constructor) throw error("native constructors cannot explicitly return");
            return new Ast.ReturnStmt(typed(r.value,resultType));
        }
        throw error("unsupported statement " + s.getClass().getSimpleName());
    }
}
