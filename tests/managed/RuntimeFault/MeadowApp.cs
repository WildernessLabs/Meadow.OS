//
//  Runtime fault recording test (issue #978).
//
//  Calls the meadow_mono_fault_test P/Invoke (apps/system/mono/mono_fault.c, OS builds with
//  ./build.sh --unittests=os), which makes a runtime fault of the kind compiled in from FAULT_KIND.
//  The OS then writes /meadow0/crash/mono_error.txt and an OS crash record and resets the board.
//  On the next boot the syslog shows the "RT Fault:" lines; read the files with
//  "meadow file list /meadow0/crash" and "meadow file read".
//
using System;
using System.Runtime.InteropServices;
using System.Threading.Tasks;
using Meadow;
using Meadow.Devices;

public class MeadowApp : App<F7CoreComputeV2>
{
    [DllImport("nuttx")]
    private static extern void meadow_mono_fault_test(int kind);

    public override async Task Run()
    {
        Console.WriteLine($"RuntimeFault: making runtime fault {FaultKind.Value} in 5 s");
        await Task.Delay(5000);
        Fault(FaultKind.Value);
        Console.WriteLine("RuntimeFault: the fault returned, which it should not do");
    }

    // A few named frames, so the managed stack in the report can be checked.
    private static void Fault(int kind)
    {
        Level2(kind);
    }

    private static void Level2(int kind)
    {
        meadow_mono_fault_test(kind);
    }
}
