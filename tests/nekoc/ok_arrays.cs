using Nekotia.User;

public static class Program
{
    static int Sum(int[] items)
    {
        int sum = 0;
        foreach (int item in items)
            sum += item;
        return sum;
    }

    public static int Main(string[] args)
    {
        foreach (var arg in args)
            Console.WriteLine(arg);
        int[] values = { 1, 2, 3 };
        var indices = new[] { 0, 1 };
        int[] squares = new int[values.Length];
        for (int i = 0; i < values.Length; i++)
            squares[i] = values[i] * values[i];
        return Sum(squares) + indices[0] - 14;
    }
}
