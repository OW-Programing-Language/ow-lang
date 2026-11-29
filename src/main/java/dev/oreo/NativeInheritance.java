package dev.oreo;

import java.util.*;

final class NativeInheritance {
    static Ast.ClassDecl flatten(Ast.ClassDecl c, Map<String,Ast.ClassDecl> all, Set<String> interfaces, Set<String> visiting) {
        if (!visiting.add(c.name)) throw new RuntimeException("Native inheritance cycle: " + c.name);
        List<String> bases = c.supers.stream().filter(n -> !interfaces.contains(n)).toList();
        if (bases.isEmpty()) {
            visiting.remove(c.name);
            return new Ast.ClassDecl(c.name,List.of(),c.fields,c.methods,c.annotations);
        }
        if (bases.size() != 1) throw new RuntimeException("Native classes support one concrete base");
        Ast.ClassDecl parent = all.get(bases.get(0));
        if (parent == null || !parent.annotations.equals(List.of("Native")))
            throw new RuntimeException("Native parent must be @Native");
        parent = flatten(parent,all,interfaces,visiting);
        new NativeObjectShape(parent);
        List<Ast.FieldDecl> fields = new ArrayList<>(parent.fields);
        fields.addAll(c.fields);
        Map<String,Ast.MethodDecl> methods = new LinkedHashMap<>();
        for (Ast.MethodDecl m : parent.methods) methods.put(m.name,m);
        Set<String> own = new HashSet<>();
        for (Ast.MethodDecl m : c.methods) {
            if (!own.add(m.name)) throw new RuntimeException("Duplicate method " + m.name);
            Ast.MethodDecl previous = methods.get(m.name);
            if (previous != null && !m.name.equals("new") && (previous.isPrivate != m.isPrivate || !previous.paramTypes.equals(m.paramTypes)
                    || !Objects.equals(previous.returnType,m.returnType)))
                throw new RuntimeException("Incompatible native override " + m.name);
            methods.put(m.name,m);
        }
        visiting.remove(c.name);
        return new Ast.ClassDecl(c.name,List.of(),fields,new ArrayList<>(methods.values()),c.annotations);
    }
}
