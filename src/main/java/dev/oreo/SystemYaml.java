package dev.oreo;

import java.io.IOException;
import java.nio.file.*;
import java.util.*;
import org.yaml.snakeyaml.LoaderOptions;
import org.yaml.snakeyaml.Yaml;
import org.yaml.snakeyaml.constructor.SafeConstructor;

final class SystemYaml {
    private static final int LIMIT = 65536;
    private SystemYaml() {}
    static Object load(Path path) {
        try {
            if (Files.size(path) > LIMIT) throw new IllegalArgumentException("YAML too large");
            return parse(Files.readString(path));
        } catch (IOException e) {
            throw new IllegalArgumentException("Cannot read YAML file", e);
        }
    }
    static Object parse(String source) {
        if (source.length() > LIMIT) throw new IllegalArgumentException("YAML too large");
        LoaderOptions options = new LoaderOptions();
        options.setAllowDuplicateKeys(false);
        options.setMaxAliasesForCollections(0);
        options.setNestingDepthLimit(32);
        options.setCodePointLimit(LIMIT);
        return convert(new Yaml(new SafeConstructor(options)).load(source), 0);
    }
    private static Object convert(Object v, int depth) {
        if (depth > 32) throw new IllegalArgumentException("YAML nesting too deep");
        if (v == null || v instanceof String || v instanceof Integer || v instanceof Boolean)
            return v;
        if (v instanceof Double n && Double.isFinite(n)) return n;
        if (v instanceof List<?> list) {
            List<Object> out = new ArrayList<>();
            for (Object x : list) out.add(convert(x, depth + 1));
            return out;
        }
        if (v instanceof Map<?, ?> map) {
            Interpreter.OwRecord out = new Interpreter.OwRecord();
            for (var entry : map.entrySet()) {
                Object key = entry.getKey();
                if (!(key instanceof String) && !(key instanceof Integer))
                    throw new IllegalArgumentException("YAML mapping keys must be strings or integers");
                String name = key.toString();
                if (out.containsKey(name)) throw new IllegalArgumentException("Duplicate normalized YAML key");
                out.put(name, convert(entry.getValue(), depth + 1));
            }
            return out;
        }
        throw new IllegalArgumentException("Unsupported YAML scalar");
    }
}
