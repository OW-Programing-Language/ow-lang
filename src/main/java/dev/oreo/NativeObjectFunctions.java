package dev.oreo;

import java.util.*;

final class NativeObjectFunctions {
    static List<Ast.FnDecl> generate(NativeObjectTypes context, NativeObjectShape shape) {
        List<Ast.FnDecl> result = new ArrayList<>();
        Ast.MethodDecl init = shape.methods.get("new");
        List<String> params = init == null ? List.of() : init.params;
        List<String> types = init == null ? List.of() : init.paramTypes;
        List<Ast.Stmt> body = new ArrayList<>();
        body.add(new Ast.SetStmt("this","array",new Ast.CallExpr("array",
                List.of(new Ast.IntLit(shape.fields.size()+1),new Ast.IntLit(0)))));
        body.add(new Ast.SetIndexStmt("this",new Ast.IntLit(0),new Ast.IntLit(shape.tag)));
        for (Ast.FieldDecl field : shape.decl.fields)
            if (field.defaultValue != null)
                body.add(new Ast.SetIndexStmt("this",new Ast.IntLit(shape.field(field.name)),field.defaultValue));
        if (init != null) {
            NativeObjectRewriter rewriter = new NativeObjectRewriter(context,params,types,shape,true,null);
            body.addAll(rewriter.block(init.body,true));
        }
        body.add(new Ast.ReturnStmt(new Ast.Var("this")));
        result.add(new Ast.FnDecl(shape.symbol("new"),params,body,List.of(),context.abi(types),"array"));
        for (Ast.MethodDecl method : shape.methods.values()) {
            if (method.name.equals("new")) continue;
            List<String> names = new ArrayList<>(List.of("this"));
            names.addAll(method.params);
            List<String> args = new ArrayList<>(List.of("array"));
            args.addAll(context.abi(method.paramTypes));
            NativeObjectRewriter rewriter = new NativeObjectRewriter(context,method.params,method.paramTypes,shape,false,method.returnType);
            result.add(new Ast.FnDecl(shape.symbol(method.name),names,rewriter.block(method.body,true),
                    List.of(),args,context.abi(method.returnType)));
            result.add(NativeObjectDispatch.generate(context,shape,method,names,args));
        }
        return result;
    }
}
