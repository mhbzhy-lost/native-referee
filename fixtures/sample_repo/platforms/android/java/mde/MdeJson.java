package mde;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Minimal JSON reader / writer for the pump facade: a plain JVM has no {@code org.json}, and the Core Duplex
 * Pump payloads (CALL_EVENT / HOST_SYNC / HOST_ASYNC / ARTIFACT_LOAD) are small JSON objects. Values map to
 * {@code Map<String, Object>}, {@code List<Object>}, {@code String}, {@code Long}, {@code Double},
 * {@code Boolean} or {@code null}.
 */
public final class MdeJson {

    private MdeJson() {}

    /** @throws MdeException MALFORMED_JSON (2) when {@code text} is not a JSON object */
    public static Map<String, Object> parseObject(String text) throws MdeException {
        Object value;
        try {
            Parser parser = new Parser(text == null ? "" : text);
            value = parser.value();
            parser.ws();
            if (parser.i != parser.s.length()) throw new IllegalArgumentException("trailing characters");
        } catch (RuntimeException e) {
            throw new MdeException(MdeException.MALFORMED_JSON, "malformed JSON: " + e.getMessage());
        }
        if (!(value instanceof Map)) {
            throw new MdeException(MdeException.MALFORMED_JSON, "malformed JSON: object expected");
        }
        @SuppressWarnings("unchecked")
        Map<String, Object> out = (Map<String, Object>) value;
        return out;
    }

    /** @return the string stored under {@code key}, or {@code null} when absent or not a string */
    public static String getString(Map<String, Object> object, String key) {
        Object value = object.get(key);
        return value instanceof String ? (String) value : null;
    }

    /** @return the number stored under {@code key}, or {@code 0} when absent or not a number */
    public static long getLong(Map<String, Object> object, String key) {
        Object value = object.get(key);
        return value instanceof Number ? ((Number) value).longValue() : 0L;
    }

    /** Serializes maps, lists, strings, numbers, booleans and null; anything else becomes {@code null}. */
    public static String write(Object value) {
        StringBuilder out = new StringBuilder();
        writeValue(value, out);
        return out.toString();
    }

    private static void writeValue(Object value, StringBuilder out) {
        if (value == null) {
            out.append("null");
        } else if (value instanceof String) {
            writeString((String) value, out);
        } else if (value instanceof Boolean || value instanceof Integer || value instanceof Long) {
            out.append(value.toString());
        } else if (value instanceof Number) {
            double d = ((Number) value).doubleValue();
            if (Double.isNaN(d) || Double.isInfinite(d)) {
                out.append("null");
            } else if (d == Math.rint(d) && Math.abs(d) < 1e15) {
                out.append((long) d);
            } else {
                out.append(d);
            }
        } else if (value instanceof Map) {
            out.append('{');
            boolean first = true;
            for (Map.Entry<?, ?> entry : ((Map<?, ?>) value).entrySet()) {
                if (!first) out.append(',');
                first = false;
                writeString(String.valueOf(entry.getKey()), out);
                out.append(':');
                writeValue(entry.getValue(), out);
            }
            out.append('}');
        } else if (value instanceof List) {
            out.append('[');
            boolean first = true;
            for (Object item : (List<?>) value) {
                if (!first) out.append(',');
                first = false;
                writeValue(item, out);
            }
            out.append(']');
        } else {
            out.append("null");
        }
    }

    private static void writeString(String text, StringBuilder out) {
        out.append('"');
        for (int i = 0; i < text.length(); i++) {
            char c = text.charAt(i);
            switch (c) {
                case '"': out.append("\\\""); break;
                case '\\': out.append("\\\\"); break;
                case '\n': out.append("\\n"); break;
                case '\r': out.append("\\r"); break;
                case '\t': out.append("\\t"); break;
                case '\b': out.append("\\b"); break;
                case '\f': out.append("\\f"); break;
                default:
                    if (c < 0x20) {
                        out.append(String.format("\\u%04x", (int) c));
                    } else {
                        out.append(c);
                    }
            }
        }
        out.append('"');
    }

    /** Recursive-descent reader; failures surface as IllegalArgumentException (mapped by parseObject). */
    private static final class Parser {
        private final String s;
        private int i;

        Parser(String s) {
            this.s = s;
        }

        void ws() {
            while (i < s.length() && (s.charAt(i) == ' ' || s.charAt(i) == '\t' || s.charAt(i) == '\n' || s.charAt(i) == '\r')) i++;
        }

        char peek() {
            if (i >= s.length()) throw new IllegalArgumentException("unexpected end of input");
            return s.charAt(i);
        }

        Object value() {
            ws();
            char c = peek();
            switch (c) {
                case '{': return object();
                case '[': return array();
                case '"': return string();
                case 't': literal("true"); return Boolean.TRUE;
                case 'f': literal("false"); return Boolean.FALSE;
                case 'n': literal("null"); return null;
                default: return number();
            }
        }

        void literal(String word) {
            if (!s.startsWith(word, i)) throw new IllegalArgumentException("bad literal at " + i);
            i += word.length();
        }

        Map<String, Object> object() {
            Map<String, Object> out = new LinkedHashMap<>();
            i++;
            ws();
            if (peek() == '}') {
                i++;
                return out;
            }
            while (true) {
                ws();
                if (peek() != '"') throw new IllegalArgumentException("object key expected at " + i);
                String key = string();
                ws();
                if (peek() != ':') throw new IllegalArgumentException("':' expected at " + i);
                i++;
                out.put(key, value());
                ws();
                char c = peek();
                i++;
                if (c == '}') return out;
                if (c != ',') throw new IllegalArgumentException("',' or '}' expected at " + (i - 1));
            }
        }

        List<Object> array() {
            List<Object> out = new ArrayList<>();
            i++;
            ws();
            if (peek() == ']') {
                i++;
                return out;
            }
            while (true) {
                out.add(value());
                ws();
                char c = peek();
                i++;
                if (c == ']') return out;
                if (c != ',') throw new IllegalArgumentException("',' or ']' expected at " + (i - 1));
            }
        }

        String string() {
            StringBuilder out = new StringBuilder();
            i++;  // opening quote
            while (true) {
                if (i >= s.length()) throw new IllegalArgumentException("unterminated string");
                char c = s.charAt(i++);
                if (c == '"') return out.toString();
                if (c != '\\') {
                    out.append(c);
                    continue;
                }
                char e = peek();
                i++;
                switch (e) {
                    case '"': out.append('"'); break;
                    case '\\': out.append('\\'); break;
                    case '/': out.append('/'); break;
                    case 'n': out.append('\n'); break;
                    case 't': out.append('\t'); break;
                    case 'r': out.append('\r'); break;
                    case 'b': out.append('\b'); break;
                    case 'f': out.append('\f'); break;
                    case 'u':
                        if (i + 4 > s.length()) throw new IllegalArgumentException("short \\u escape");
                        out.append((char) Integer.parseInt(s.substring(i, i + 4), 16));
                        i += 4;
                        break;
                    default: throw new IllegalArgumentException("bad escape at " + (i - 1));
                }
            }
        }

        Object number() {
            int start = i;
            if (peek() == '-') i++;
            while (i < s.length() && "0123456789.eE+-".indexOf(s.charAt(i)) >= 0) i++;
            String text = s.substring(start, i);
            if (text.isEmpty()) throw new IllegalArgumentException("value expected at " + start);
            if (text.indexOf('.') < 0 && text.indexOf('e') < 0 && text.indexOf('E') < 0) {
                try {
                    return Long.parseLong(text);
                } catch (NumberFormatException beyondInt64) {
                    return Double.parseDouble(text);  // RFC 8259 integers may exceed int64; keep their magnitude
                }
            }
            return Double.parseDouble(text);
        }
    }
}
