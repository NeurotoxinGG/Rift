import java.util.function.*;

public class Indy {
    record Point(int x, double y, String name) {}
    sealed interface Shape permits Circle, Square {}
    record Circle(double r) implements Shape {}
    record Square(double s) implements Shape {}
    enum Color { RED, GREEN }

    int base = 3;

    static int twice(int v) { return v * 2; }
    int addBase(int v) { return v + base; }

    static IntUnaryOperator staticRef() { return Indy::twice; }
    IntUnaryOperator capture() { return v -> v + base; }
    Function<Integer, Integer> boxed() { return this::addBase; }
    static Supplier<StringBuilder> ctor() { return StringBuilder::new; }
    static Runnable ser() { return (Runnable & java.io.Serializable) () -> {}; }
    static String concat(String a, int b, long c, char d, Object e) { return a + "=" + b + "/" + c + d + e + "!"; }
    static double area(Shape s) {
        return switch (s) {
            case Circle c -> Math.PI * c.r() * c.r();
            case Square q -> q.s() * q.s();
        };
    }
    static String label(Object o) {
        return switch (o) {
            case null -> "null";
            case Integer i when i > 3 -> "big";
            case String str -> str;
            default -> "other";
        };
    }
}
