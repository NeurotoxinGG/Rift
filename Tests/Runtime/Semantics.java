import java.util.*;
import java.util.function.*;

public class Semantics {
    interface Shape { double area(); default String kind() { return "shape"; } }
    record Circle(double r) implements Shape { public double area() { return Math.PI * r * r; } }
    record Rect(double w, double h) implements Shape {
        public double area() { return w * h; }
        public String kind() { return "rect"; }
    }
    enum Color { RED, GREEN, BLUE; Color next() { return values()[(ordinal() + 1) % 3]; } }

    static abstract class Animal {
        static int created;
        final String name;
        Animal(String name) { this.name = name; created++; }
        abstract String sound();
        public String toString() { return name + " says " + sound(); }
    }
    static class Dog extends Animal { Dog() { super("dog"); } String sound() { return "woof"; } }
    static class Cat extends Animal { Cat() { super("cat"); } String sound() { return "meow"; } }

    static int depth(int n) { return n == 0 ? 0 : 1 + depth(n - 1); }

    static String tryFinally(int mode) {
        StringBuilder sb = new StringBuilder();
        try {
            sb.append("t");
            if (mode == 1) throw new IllegalStateException("x");
            if (mode == 2) return sb.append("r").toString();
        } catch (IllegalStateException e) {
            sb.append("c").append(e.getMessage());
        } finally {
            sb.append("f");
        }
        return sb.toString();
    }

    static int sw(String s) {
        switch (s) {
            case "alpha": return 1;
            case "beta": return 2;
            case "gamma": return 3;
            default: return -1;
        }
    }

    static String pattern(Object o) {
        return switch (o) {
            case Integer i when i > 10 -> "big int " + i;
            case Integer i -> "int " + i;
            case String s -> "str " + s.length();
            case Circle c -> "circle " + c.r();
            default -> "other";
        };
    }

    static long fib(int n) { long a = 0, b = 1; for (int i = 0; i < n; i++) { long t = a + b; a = b; b = t; } return a; }

    static int sumVar(int... xs) { int s = 0; for (int x : xs) s += x; return s; }

    static synchronized int syncAdd(int a, int b) { return a + b; }

    public static void main(String[] args) throws Exception {
        // integer arithmetic
        System.out.println(Integer.MAX_VALUE + 1);
        System.out.println(Integer.MIN_VALUE / -1);
        System.out.println(Integer.MIN_VALUE % -1);
        System.out.println(-7 / 2 + " " + -7 % 2 + " " + 7 / -2 + " " + 7 % -2);
        System.out.println((1 << 33) + " " + (1L << 65) + " " + (-1 >>> 28) + " " + (-1L >>> 60) + " " + (-16 >> 2));
        System.out.println((byte) 200 + " " + (short) 70000 + " " + (char) 65 + " " + (int) 'z' + " " + (byte) -129);
        System.out.println(Long.MAX_VALUE + " " + Long.MIN_VALUE + " " + (Long.MAX_VALUE + 1));
        System.out.println(fib(90) + " " + Long.numberOfTrailingZeros(1024) + " " + Integer.bitCount(0xF0F0));
        System.out.println(Math.floorMod(-7, 3) + " " + Math.abs(-5) + " " + Math.max(3L, 9L) + " " + Integer.reverse(1));
        // floating point
        System.out.println(0.1 + 0.2);
        System.out.println(1.0 / 0 + " " + -1.0 / 0 + " " + 0.0 / 0 + " " + (float) 1 / 3);
        System.out.println((int) Double.NaN + " " + (int) 1e20 + " " + (long) -1e30 + " " + (int) -2.7 + " " + (long) 2.9f);
        double nan = Double.NaN;
        System.out.println((nan < 1) + " " + (nan > 1) + " " + (nan == nan) + " " + (nan != nan) + " " + Double.compare(nan, 1));
        System.out.println(Math.sqrt(2) + " " + Math.sin(1) + " " + Math.pow(2, 0.5) + " " + Math.round(2.5) + " " + Math.round(-2.5));
        System.out.println(Float.MAX_VALUE + " " + Double.MIN_VALUE + " " + 1e-5 + " " + 123456789.0 + " " + 1.0f);
        System.out.println(Double.toString(3.14159) + " " + Float.toString(2.5e-3f) + " " + Double.parseDouble("1e3"));
        System.out.println(5.5 % 2 + " " + -5.5 % 2 + " " + Math.floor(-1.5) + " " + Math.ceil(-1.5));
        // strings
        String s = "Hello, World";
        System.out.println(s.length() + " " + s.charAt(4) + " " + s.indexOf("World") + " " + s.toUpperCase() + " " + s.substring(7));
        System.out.println(s.hashCode() + " " + "".hashCode() + " " + "été".hashCode() + " " + "你好".length());
        System.out.println(String.join("-", List.of("a", "b", "c")) + " " + "a,b,,c".split(",").length + " " + " trim ".trim() + "|");
        System.out.println("abc".compareTo("abd") + " " + "abc".equals("ab" + "c") + " " + ("ab" + "c" == "abc") + " " + "x".repeat(3));
        System.out.println(new StringBuilder("stressed").reverse() + " " + String.valueOf(new char[] {'o', 'k'}) + " " + "A".toLowerCase());
        System.out.println(String.format("%d %5.2f %s %x %08d %-4s|", 42, 3.14159, "fmt", 255, 123, "ab"));
        System.out.println(Integer.toHexString(-1) + " " + Long.toBinaryString(10) + " " + Integer.parseInt("-123") + " " + Integer.valueOf(127) == "" + Integer.valueOf(127));
        System.out.println("你好世界" + " " + "café".getBytes("UTF-8").length + " " + new String(new byte[] {72, 105}, "US-ASCII"));
        // collections
        Map<String, Integer> map = new HashMap<>();
        for (String w : "the quick brown fox jumps over the lazy dog the end".split(" ")) map.merge(w, 1, Integer::sum);
        System.out.println(new TreeMap<>(map));
        System.out.println(map.get("the") + " " + map.containsKey("fox") + " " + map.get("cat") + " " + map.size());
        List<Integer> list = new ArrayList<>();
        for (int i = 0; i < 20; i++) list.add((i * 7) % 13);
        Collections.sort(list);
        System.out.println(list);
        list.sort(Comparator.reverseOrder());
        System.out.println(list.subList(0, 5) + " " + list.indexOf(12) + " " + list.contains(99));
        Set<String> set = new LinkedHashSet<>(List.of("z", "y", "x"));
        set.add("y");
        System.out.println(set + " " + new TreeSet<>(set).first());
        Deque<Integer> dq = new ArrayDeque<>();
        dq.push(1); dq.addLast(2); dq.offerFirst(0);
        System.out.println(dq + " " + dq.pollLast() + " " + dq.peekFirst());
        PriorityQueue<Integer> pq = new PriorityQueue<>(List.of(5, 1, 4, 2, 3));
        StringBuilder pqs = new StringBuilder();
        while (!pq.isEmpty()) pqs.append(pq.poll());
        System.out.println(pqs);
        int[] arr = {5, 3, 9, 1, 7};
        Arrays.sort(arr);
        System.out.println(Arrays.toString(arr) + " " + Arrays.binarySearch(arr, 7) + " " + Arrays.stream(arr).sum());
        int[][] grid = new int[3][4];
        grid[2][3] = 5;
        System.out.println(grid.length + " " + grid[0].length + " " + Arrays.deepToString(grid));
        Object[] objs = new String[2];
        try { objs[0] = 1; } catch (ArrayStoreException e) { System.out.println("ASE " + e.getMessage()); }
        // OOP
        List<Animal> animals = List.of(new Dog(), new Cat(), new Dog());
        System.out.println(animals + " " + Animal.created);
        Shape[] shapes = {new Circle(1), new Rect(2, 3)};
        for (Shape sh : shapes) System.out.println(sh + " " + sh.kind() + " " + String.format("%.3f", sh.area()));
        System.out.println(new Circle(2).equals(new Circle(2)) + " " + new Rect(1, 2).hashCode() + " " + Color.RED.next() + " " + Color.valueOf("BLUE").ordinal());
        System.out.println(pattern(5) + ", " + pattern(50) + ", " + pattern("abc") + ", " + pattern(new Circle(3)) + ", " + pattern(1.0));
        // control flow
        System.out.println(sw("beta") + " " + sw("delta") + " " + tryFinally(0) + " " + tryFinally(1) + " " + tryFinally(2));
        System.out.println(depth(3000) + " " + sumVar() + " " + sumVar(1, 2, 3) + " " + syncAdd(2, 3));
        try { Object o = "s"; Integer i = (Integer) o; System.out.println(i); }
        catch (ClassCastException e) { System.out.println("CCE"); }
        try { int[] a = new int[2]; a[2] = 1; } catch (ArrayIndexOutOfBoundsException e) { System.out.println(e.getMessage()); }
        try { String n = null; n.length(); } catch (NullPointerException e) { System.out.println("NPE"); }
        try { System.out.println(1 / (args.length)); } catch (ArithmeticException e) { System.out.println(e.getMessage()); }
        try { throw new Error("custom"); } catch (Throwable t) { System.out.println(t); }
        label:
        for (int i = 0; i < 5; i++) for (int j = 0; j < 5; j++) { if (i * j == 6) { System.out.println(i + "," + j); break label; } }
        // lambdas and streams
        Function<Integer, Integer> sq = x -> x * x;
        BiFunction<Integer, Integer, Integer> add = Integer::sum;
        Supplier<List<String>> sup = ArrayList::new;
        System.out.println(sq.andThen(x -> x + 1).apply(5) + " " + add.apply(2, 3) + " " + sup.get().size());
        System.out.println(java.util.stream.IntStream.rangeClosed(1, 10).filter(x -> x % 2 == 0).map(x -> x * x).sum());
        System.out.println(java.util.stream.Stream.of("b", "a", "c").sorted().map(String::toUpperCase).toList());
        System.out.println(java.util.stream.Stream.of("apple", "avocado", "banana").collect(java.util.stream.Collectors.groupingBy((String w) -> w.charAt(0), () -> new TreeMap<Character, Long>(), java.util.stream.Collectors.counting())));
        Runnable r = () -> System.out.println("run " + s.length());
        r.run();
        Optional<String> opt = Optional.of("v").map(v -> v + "!");
        System.out.println(opt.orElse("none") + " " + Optional.empty().isPresent());
        // boxing and identity
        Integer a1 = 127, a2 = 127, b1 = 128, b2 = 128;
        System.out.println((a1 == a2) + " " + (b1 == b2) + " " + b1.equals(b2) + " " + Long.valueOf(5).hashCode() + " " + Boolean.hashCode(true));
        Object o1 = new Object();
        System.out.println((o1.hashCode() == o1.hashCode()) + " " + (System.identityHashCode(o1) == o1.hashCode()) + " " + o1.getClass().getName());
        System.out.println(int[].class.getName() + " " + String[][].class.getSimpleName() + " " + Map.Entry.class.getName() + " " + int.class);
        // reflection
        java.lang.reflect.Method m = Semantics.class.getDeclaredMethod("fib", int.class);
        System.out.println(m.getName() + " " + m.invoke(null, 10) + " " + m.getReturnType());
        java.lang.reflect.Field f = Animal.class.getDeclaredField("created");
        System.out.println(f.getInt(null) + " " + f.getType() + " " + java.lang.reflect.Modifier.isStatic(f.getModifiers()));
        Object made = Dog.class.getDeclaredConstructor().newInstance();
        System.out.println(made + " " + Class.forName("java.util.ArrayList").getDeclaredConstructor().newInstance());
        // threads
        int[] counter = {0};
        Thread[] ts = new Thread[4];
        for (int i = 0; i < ts.length; i++) {
            ts[i] = new Thread(() -> { for (int k = 0; k < 1000; k++) synchronized (counter) { counter[0]++; } });
            ts[i].start();
        }
        for (Thread t : ts) t.join();
        System.out.println("threads " + counter[0]);
        java.util.concurrent.ConcurrentHashMap<String, Integer> chm = new java.util.concurrent.ConcurrentHashMap<>();
        chm.put("a", 1); chm.computeIfAbsent("b", k -> 2); chm.merge("a", 5, Integer::sum);
        System.out.println(new TreeMap<>(chm));
        java.util.concurrent.atomic.AtomicLong al = new java.util.concurrent.atomic.AtomicLong();
        al.addAndGet(5); al.compareAndSet(5, 9);
        java.util.concurrent.atomic.AtomicReference<String> ar = new java.util.concurrent.atomic.AtomicReference<>("x");
        ar.compareAndSet("x", "y");
        System.out.println(al.get() + " " + ar.get());
        StringBuilder big = new StringBuilder();
        for (int i = 0; i < 100000; i++) big.append((char) ('a' + i % 26));
        System.out.println(big.length() + " " + big.toString().hashCode());
        System.out.println(new java.math.BigInteger("123456789012345678901234567890").multiply(java.math.BigInteger.valueOf(987654321)));
        System.out.println(new java.math.BigDecimal("1.10").add(new java.math.BigDecimal("2.205")));
        Random rnd = new Random(42);
        System.out.println(rnd.nextInt(100) + " " + rnd.nextLong() + " " + rnd.nextDouble());
        System.out.println(UUID.nameUUIDFromBytes("x".getBytes()) + " " + Objects.hash(1, 2, 3));
        System.out.println("done");
    }
}
