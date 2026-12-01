package dev.oreo;

import java.util.*;

final class NativeObjectFunctions {
    private static Ast.Stmt setField(String field,String kind,Ast.Expr value) {
        return new Ast.CallStmt(new Ast.CallExpr("__ow_obj_builtin_set_"+kind,
            List.of(new Ast.Var("this"),new Ast.StringLit(field),value)));
    }

    static List<Ast.FnDecl> generate(NativeObjectTypes context, NativeObjectShape shape) {
        List<Ast.FnDecl> result = new ArrayList<>(NativeObjectTypeChecks.generate(context,shape));
        if (shape.contract) {
            for (Ast.MethodDecl method : shape.methods.values()) {
                List<String> names = new ArrayList<>(List.of("this")); names.addAll(method.params);
                List<String> args = new ArrayList<>(List.of("mixed_map")); args.addAll(context.abi(method.paramTypes));
                result.add(NativeObjectDispatch.generate(context,shape,method,names,args));
            }
            return result;
        }
        Ast.MethodDecl init = shape.methods.get("new");
        List<String> params = init == null ? List.of() : init.params;
        List<String> types = init == null ? List.of() : init.paramTypes;
        List<Ast.Stmt> body = new ArrayList<>();
        body.add(new Ast.SetStmt("this","mixed_map",new Ast.CallExpr("__ow_obj_builtin_alloc",List.of())));
        body.add(setField("$type","int",new Ast.IntLit(shape.tag)));
        NativeObjectRewriter defaults = new NativeObjectRewriter(context,List.of(),List.of(),null,false,null);
        for (Ast.FieldDecl field : shape.decl.fields) {
            Ast.Expr initial = field.defaultValue;
            if (initial == null) initial = switch (field.typeName) {
                case "int" -> new Ast.IntLit(0);
                case "float" -> new Ast.FloatLit(0.0);
                case "string" -> new Ast.StringLit("");
                default -> null;
            };
            if (initial != null) body.add(setField(field.name,context.fieldKind(field.typeName),defaults.typed(initial,field.typeName)));
        }
        if (init != null) {
            NativeObjectRewriter rewriter = new NativeObjectRewriter(context,params,types,shape,true,null);
            body.addAll(rewriter.block(init.body,true));
        }
        body.add(new Ast.ReturnStmt(new Ast.Var("this")));
        result.add(new Ast.FnDecl(shape.symbol("new"),params,body,List.of(),context.abi(types),"mixed_map"));
        for (Ast.MethodDecl method : shape.methods.values()) {
            if (method.name.equals("new")) continue;
            List<String> names = new ArrayList<>(List.of("this"));
            names.addAll(method.params);
            List<String> args = new ArrayList<>(List.of("mixed_map"));
            args.addAll(context.abi(method.paramTypes));
            NativeObjectRewriter rewriter = new NativeObjectRewriter(context,method.params,method.paramTypes,shape,false,method.returnType);
            result.add(new Ast.FnDecl(shape.symbol(method.name),names,rewriter.block(method.body,true),
                    List.of(),args,context.abi(method.returnType)));
            result.add(NativeObjectDispatch.generate(context,shape,method,names,args));
        }
        return result;
    }
}
