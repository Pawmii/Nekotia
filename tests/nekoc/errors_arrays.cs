public static class Program
{
    public static int[] Escapes;                  // error NEKO0201
    static int[] ReturnArray(int[] a) => a;      // error NEKO0201
    static void RefArray(ref int[] a) { }        // error NEKO0201
    public static void Main()
    {
        int[,] table = new int[2, 2];            // error NEKO0201
        int[] values = new int[4];
        int[] alias = values;                    // error NEKO0300
        values = new int[3];                     // error NEKO0300
    }
}
