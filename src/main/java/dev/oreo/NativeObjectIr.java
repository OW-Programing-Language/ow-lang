package dev.oreo;

/** Objects share the nested-map ARC runtime; these typed getters consume
 * the owned tagged result and transfer its payload to the caller. */
final class NativeObjectIr {
    static String generate() {
        StringBuilder out = new StringBuilder();
        getter(out,"int","i32",0,1);
        getter(out,"string","%ow.string",1,2);
        getter(out,"ref","%ow.mixedmap*",4,3);
        getter(out,"float","double",5,4);
        out.append("""
                define %ow.mixed @__ow_native_obj_wrap_float(double %value) {
                entry:
                  %tag = insertvalue %ow.mixed zeroinitializer, i32 5, 0
                  %result = insertvalue %ow.mixed %tag, double %value, 4
                  ret %ow.mixed %result
                }
                """);
        return out.toString();
    }

    private static void getter(StringBuilder out,String name,String type,int tag,int slot) {
        out.append("define ").append(type).append(" @__ow_native_obj_get_").append(name)
            .append("(%ow.mixedmap* %map, %ow.string %key) {\nentry:\n")
            .append("  %v = call %ow.mixed @__ow_native_mixedmap_get(%ow.mixedmap* %map, %ow.string %key)\n")
            .append("  %tag = extractvalue %ow.mixed %v, 0\n")
            .append("  %ok = icmp eq i32 %tag, ").append(tag).append("\n")
            .append("  br i1 %ok, label %valid, label %invalid\n")
            .append("invalid:\n  call void @abort()\n  unreachable\nvalid:\n")
            .append("  %value = extractvalue %ow.mixed %v, ").append(slot).append("\n");
        if (tag == 4) out.append("  %ref = bitcast i8* %value to %ow.mixedmap*\n");
        out.append("  ret ").append(type).append(tag == 4 ? " %ref" : " %value").append("\n}\n");
    }
}
