public class Hello {
    static int counter;
    int value;
    byte[] bytes = new byte[4];

    static int sum(int[] a) {
        int s = 0;
        for (int i = 0; i < a.length; i++)
            s += a[i];
        return s;
    }

    synchronized int tryIt(String s) {
        try {
            return Integer.parseInt(s) + value;
        } catch (NumberFormatException e) {
            return -1;
        } finally {
            counter++;
        }
    }

    byte first() {
        return bytes[0];
    }

    static long mix(long a, double d, boolean flag) {
        return flag ? a * 31 + (long) d : a ^ (a >>> 7);
    }

    public static void main(String[] args) {
        System.out.println("hi " + sum(new int[] {1, 2, 3}) + new Hello().tryIt("42"));
    }
}
