// The phone at the end of the cable: its loader speaks the fastboot protocol over WinUSB, also while iOS runs
// (arch/arm64/boot/src/usb.c, drop.c). One command, one answer.
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace AppInstaller
{
	class PhoneException : Exception { public PhoneException(string what) : base(what) { } }

	// The loader says no ("FAIL..."): the cable is fine
	class RefusedException : PhoneException { public RefusedException(string what) : base(what) { } }

	class Phone : IDisposable
	{
		static readonly Guid Interface = new Guid("F72FE0D4-CBCB-407D-8814-9ED673D0DD6B");      // usbfn.c's
		SafeFileHandle file;
		IntPtr usb = IntPtr.Zero;
		byte pipeIn, pipeOut;

		// The phone, or null: none is plugged in. Another program may be talking to it: it is waited for a while.
		public static Phone Find(int waitMs)
		{
			for (int waited = 0; ; waited += 100) {
				string path = FirstPath();

				if (path != null) {
					Phone phone = new Phone();

					if (phone.Open(path)) {
						return phone;
					}
					phone.Dispose();
				}
				if (waited >= waitMs) {
					return null;
				}
				Thread.Sleep(100);
			}
		}

		// "getvar:NAME"
		public string Ask(string name) { return Command("getvar:" + name); }

		public string Command(string command)
		{
			byte[] bytes = Encoding.ASCII.GetBytes(command);

			Write(bytes, bytes.Length);
			return Answer("OKAY");
		}

		// One piece of a file. False: the last one has not been read yet.
		public bool Send(byte[] piece, int length)
		{
			byte[] command = Encoding.ASCII.GetBytes("download:" + length.ToString("x8"));

			Write(command, command.Length);
			try {
				Answer("DATA");
			} catch (RefusedException e) {
				if (e.Message == "full") {
					return false;
				}
				throw;
			}
			Write(piece, length);
			Answer("OKAY");
			return true;
		}

		string Answer(string wanted)
		{
			byte[] buffer = new byte[512];
			int got;

			for (;;) {
				if (!WinUsb_ReadPipe(usb, pipeIn, buffer, buffer.Length, out got, IntPtr.Zero)) {
					throw new PhoneException("The phone does not answer. Is the cable in?");
				}
				string text = Encoding.ASCII.GetString(buffer, 0, got);

				if (text.StartsWith("INFO")) {
					continue;
				}
				if (text.StartsWith("FAIL")) {
					throw new RefusedException(text.Substring(4));
				}
				if (!text.StartsWith(wanted)) {
					throw new PhoneException("The phone gives an answer that makes no sense.");
				}
				return text.Substring(4);
			}
		}

		void Write(byte[] bytes, int length)
		{
			const int most = 1 << 20;
			int at = 0, went;

			while (at < length) {
				GCHandle pinned = GCHandle.Alloc(bytes, GCHandleType.Pinned);
				bool fine;

				try {
					fine = WinUsb_WritePipe(usb, pipeOut, new IntPtr(pinned.AddrOfPinnedObject().ToInt64() + at), Math.Min(most, length - at),
						out went, IntPtr.Zero);
				} finally {
					pinned.Free();
				}
				if (!fine || went <= 0) {
					throw new PhoneException("The phone does not take more. Is the cable in?");
				}
				at += went;
			}
		}

		bool Open(string path)
		{
			UsbInterface about;
			PipeInformation pipe;
			int timeout = 10000;

			file = CreateFile(path, 0xC0000000, 3, IntPtr.Zero, 3, 0x40000080, IntPtr.Zero);
			if (file.IsInvalid || !WinUsb_Initialize(file, out usb) || !WinUsb_QueryInterfaceSettings(usb, 0, out about)) {
				return false;
			}
			for (byte i = 0; i < about.Endpoints; i++) {
				if (WinUsb_QueryPipe(usb, 0, i, out pipe) && pipe.Type == 2) {
					if ((pipe.Id & 0x80) != 0) {
						pipeIn = pipe.Id;
					} else {
						pipeOut = pipe.Id;
					}
				}
			}
			if (pipeIn == 0 || pipeOut == 0) {
				return false;
			}
			WinUsb_SetPipePolicy(usb, pipeIn, 3, 4, ref timeout);
			WinUsb_SetPipePolicy(usb, pipeOut, 3, 4, ref timeout);
			return true;
		}

		public void Dispose()
		{
			if (usb != IntPtr.Zero) {
				WinUsb_Free(usb);
				usb = IntPtr.Zero;
			}
			if (file != null) {
				file.Dispose();
				file = null;
			}
		}

		static string FirstPath()
		{
			Guid guid = Interface;
			IntPtr set = SetupDiGetClassDevs(ref guid, IntPtr.Zero, IntPtr.Zero, 0x12);     // present, by interface

			if (set == new IntPtr(-1)) {
				return null;
			}
			try {
				DeviceInterface data = new DeviceInterface();

				data.Size = Marshal.SizeOf(typeof(DeviceInterface));
				for (int i = 0; SetupDiEnumDeviceInterfaces(set, IntPtr.Zero, ref guid, i, ref data); i++) {
					int needed;

					SetupDiGetDeviceInterfaceDetail(set, ref data, IntPtr.Zero, 0, out needed, IntPtr.Zero);
					if (needed <= 0) {
						continue;
					}
					IntPtr detail = Marshal.AllocHGlobal(needed);

					try {
						Marshal.WriteInt32(detail, IntPtr.Size == 8 ? 8 : 6);
						if (SetupDiGetDeviceInterfaceDetail(set, ref data, detail, needed, out needed, IntPtr.Zero)) {
							string path = Marshal.PtrToStringUni(new IntPtr(detail.ToInt64() + 4));

							// (Google's number for a fastboot: an Android phone in its adb has the same interface, another number)
							if (path != null && path.IndexOf("vid_18d1&pid_d00d", StringComparison.OrdinalIgnoreCase) >= 0) {
								return path;
							}
						}
					} finally {
						Marshal.FreeHGlobal(detail);
					}
				}
			} finally {
				SetupDiDestroyDeviceInfoList(set);
			}
			return null;
		}

		[StructLayout(LayoutKind.Sequential)]
		struct DeviceInterface { public int Size; public Guid Class; public int Flags; public IntPtr Reserved; }
		[StructLayout(LayoutKind.Sequential, Pack = 1)]
		struct UsbInterface { public byte Length, Kind, Number, Alternate, Endpoints, Class, SubClass, Protocol, Name; }
		[StructLayout(LayoutKind.Sequential)]
		struct PipeInformation { public int Type; public byte Id; public ushort Packet; public byte Interval; }

		[DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
		static extern IntPtr SetupDiGetClassDevs(ref Guid guid, IntPtr enumerator, IntPtr parent, int flags);
		[DllImport("setupapi.dll", SetLastError = true)]
		static extern bool SetupDiEnumDeviceInterfaces(IntPtr set, IntPtr info, ref Guid guid, int index, ref DeviceInterface data);
		[DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
		static extern bool SetupDiGetDeviceInterfaceDetail(IntPtr set, ref DeviceInterface data, IntPtr detail, int size, out int needed, IntPtr info);
		[DllImport("setupapi.dll")]
		static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);
		[DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
		static extern SafeFileHandle CreateFile(string name, uint access, int share, IntPtr security, int how, int flags, IntPtr template);
		[DllImport("winusb.dll", SetLastError = true)]
		static extern bool WinUsb_Initialize(SafeFileHandle file, out IntPtr usb);
		[DllImport("winusb.dll")]
		static extern bool WinUsb_Free(IntPtr usb);
		[DllImport("winusb.dll")]
		static extern bool WinUsb_QueryInterfaceSettings(IntPtr usb, byte alternate, out UsbInterface about);
		[DllImport("winusb.dll")]
		static extern bool WinUsb_QueryPipe(IntPtr usb, byte alternate, byte index, out PipeInformation pipe);
		[DllImport("winusb.dll")]
		static extern bool WinUsb_SetPipePolicy(IntPtr usb, byte pipe, int policy, int size, ref int value);
		[DllImport("winusb.dll", SetLastError = true)]
		static extern bool WinUsb_ReadPipe(IntPtr usb, byte pipe, byte[] buffer, int size, out int got, IntPtr overlapped);
		[DllImport("winusb.dll", SetLastError = true)]
		static extern bool WinUsb_WritePipe(IntPtr usb, byte pipe, IntPtr buffer, int size, out int went, IntPtr overlapped);
	}
}
