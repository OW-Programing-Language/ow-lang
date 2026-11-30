package dev.oreo;

import java.util.*;

final class NativeObjectTypeChecks {
    static String symbol(NativeObjectShape shape,String op) {
        return "__ow_obj_type_" + op + "_" + shape.symbol("type");
    }

    static List<Ast.FnDecl> generate(NativeObjectTypes types,NativeObjectShape shape) {
        List<Ast.Expr> ref = List.of(new Ast.Var("this"));
        List<Ast.Stmt> test = new ArrayList<>();
        Ast.Expr tag = new Ast.CallExpr("__ow_obj_builtin_get_int",
                List.of(new Ast.Var("this"),new Ast.StringLit("$type")));
        test.add(new Ast.SetStmt("tag","int",tag));
        for (NativeObjectShape candidate : types.shapes.values()) {
            if (candidate.contract || !shape.accepts(candidate)) continue;
            Ast.Expr condition = new Ast.Compare("==",new Ast.Var("tag"),new Ast.IntLit(candidate.tag));
            test.add(new Ast.IfStmt(condition,List.of(new Ast.ReturnStmt(new Ast.IntLit(1))),List.of()));
        }
        test.add(new Ast.ReturnStmt(new Ast.IntLit(0)));
        Ast.FnDecl is = new Ast.FnDecl(symbol(shape,"is"),List.of("this"),test,List.of(),List.of("mixed_map"),"int");
        Ast.Expr check = new Ast.Compare("==",new Ast.CallExpr(symbol(shape,"is"),ref),new Ast.IntLit(0));
        Ast.Stmt trap = new Ast.CallStmt(new Ast.CallExpr("__ow_obj_builtin_trap",List.of()));
        Ast.FnDecl cast = new Ast.FnDecl(symbol(shape,"cast"),List.of("this"),
                List.of(new Ast.IfStmt(check,List.of(trap),List.of()),new Ast.ReturnStmt(ref.get(0))),
                List.of(),List.of("mixed_map"),"mixed_map");
        return List.of(is,cast);
    }
}
