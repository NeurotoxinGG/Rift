public class Fold {
    static boolean lt(double a, double b) { return a < b; }
    static boolean ge(float a, float b) { return a >= b; }
    static boolean ne(double a, double b) { return a != b; }
    static int consts() { int x = 7; long y = 1L << 40; return (int) (x * 8 + (y >>> 38) - Integer.MIN_VALUE / -1); }
    static int nan() { return (int) Double.NaN + (int) 1e30f; }
    static boolean flag(boolean b) { return b == true; }
}
