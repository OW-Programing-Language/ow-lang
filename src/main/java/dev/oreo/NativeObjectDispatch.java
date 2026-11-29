package dev.oreo;

import java.util.*;

final class NativeObjectDispatch {
    static Ast.FnDecl generate(NativeObjectTypes types, NativeObjectShape base,
            Ast.MethodDecl method, List<String> names,List<String> abi) {
        List<Ast.Stmt> body = new ArrayList<>();
        List<Ast.Expr> args = names.stream().map(n -> (Ast.Expr)new Ast.Var(n)).toList();
        for (NativeObjectShape child : types.shapes.values()) {
            if (child == base || !base.accepts(child)) continue;
            Ast.Expr tag = new Ast.CallExpr("__ow_obj_builtin_get_int",List.of(new Ast.Var("this"),new Ast.StringLit("$type")));
            Ast.Expr condition = new Ast.Compare("==",tag,new Ast.IntLit(child.tag));
            Ast.Stmt invoke = new Ast.ReturnStmt(new Ast.CallExpr(child.symbol(method.name),args));
            body.add(new Ast.IfStmt(condition,List.of(invoke),List.of()));
        }
        // Every source-level reference is checked before lowering, so only
        // the base class or one of its descendants can reach this dispatcher.
        body.add(new Ast.ReturnStmt(new Ast.CallExpr(base.symbol(method.name),args)));
        return new Ast.FnDecl(base.dispatch(method.name),names,body,List.of(),abi,types.abi(method.returnType));
    }
}
