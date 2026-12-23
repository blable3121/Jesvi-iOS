// What is in an IPA: the application's name, and whether its programs are still locked with Apple's FairPlay ("encrypted"). The
// file is read, never unpacked or run.
using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Text;

namespace AppInstaller
{
	class IpaException : Exception { public IpaException(string what) : base(what) { } }

	class Ipa
	{
		public string Path, Name, Version = "", Identifier = "";
		public long Size;
		public string Locked;           // the first program that is encrypted; null: none is

		public static Ipa Read(string path)
		{
			Ipa ipa = new Ipa();
			string bundle = null;
			int programs = 0;

			ipa.Path = path;
			ipa.Size = new FileInfo(path).Length;
			ipa.Name = System.IO.Path.GetFileNameWithoutExtension(path);
			try {
				using (ZipArchive zip = ZipFile.OpenRead(path)) {
					foreach (ZipArchiveEntry e in zip.Entries) {
						string[] parts = e.FullName.Split('/');

						if (parts.Length == 3 && parts[0] == "Payload" && parts[1].EndsWith(".app") && parts[2] == "Info.plist") {
							bundle = "Payload/" + parts[1] + "/";
							using (Stream s = e.Open()) {
								ipa.ReadInfo(ReadAll(s, 4 << 20));
							}
						}
					}
					if (bundle == null) {
						throw new IpaException("This is not an IPA: there is no app in it.");
					}
					foreach (ZipArchiveEntry e in zip.Entries) {
						// (the watch's part is not for this phone, and often left locked)
						if (!e.FullName.StartsWith(bundle) || e.FullName.StartsWith(bundle + "Watch/") || e.Length < 4096) {
							continue;
						}
						using (Stream s = e.Open()) {
							bool program;
							bool locked = MachO.IsEncrypted(s, out program);

							programs += program ? 1 : 0;
							if (locked && ipa.Locked == null) {
								ipa.Locked = e.Name;
							}
						}
					}
				}
			} catch (InvalidDataException) {
				throw new IpaException("This file is not an IPA, or it is broken.");
			}
			if (programs == 0) {
				throw new IpaException("This is not an IPA for a phone: there is no program in it.");
			}
			return ipa;
		}

		void ReadInfo(byte[] bytes)
		{
			Dictionary<string, string> info = Plist.Strings(bytes);
			string v;

			if (info.TryGetValue("CFBundleDisplayName", out v) && v != "" || info.TryGetValue("CFBundleName", out v) && v != "") {
				Name = v;
			}
			if (info.TryGetValue("CFBundleShortVersionString", out v)) {
				Version = v;
			}
			if (info.TryGetValue("CFBundleIdentifier", out v)) {
				Identifier = v;
			}
		}

		static byte[] ReadAll(Stream s, int most)
		{
			MemoryStream all = new MemoryStream();
			byte[] piece = new byte[65536];
			int n;

			while ((n = s.Read(piece, 0, piece.Length)) > 0) {
				all.Write(piece, 0, n);
				if (all.Length > most) {
					throw new IpaException("This IPA is broken: its Info.plist is far too large.");
				}
			}
			return all.ToArray();
		}
	}

	static class MachO
	{
		const uint Magic64 = 0xfeedfacf, Magic32 = 0xfeedface;
		const uint EncryptionInfo = 0x21, EncryptionInfo64 = 0x2c;

		// Is any of the programs in it (a fat file has several) encrypted? Reads no more than it needs.
		public static bool IsEncrypted(Stream s, out bool program)
		{
			byte[] head = Take(s, 4096);

			program = false;
			if (head.Length < 32) {
				return false;
			}
			if (Big(head, 0) == 0xcafebabe && Big(head, 4) >= 1 && Big(head, 4) <= 8) {
				long at = head.Length;
				List<long> offsets = new List<long>();
				bool any = false;

				for (int i = 0; i < Big(head, 4); i++) {
					offsets.Add(Big(head, 8 + 20 * i + 8));
				}
				offsets.Sort();
				foreach (long offset in offsets) {
					if (offset < at) {
						return any;             // (a Java class has the same first bytes)
					}
					Skip(s, offset - at);
					byte[] slice = Take(s, 4096);

					at = offset + slice.Length;
					if (IsProgram(slice)) {
						byte[] whole = Commands(slice, s, ref at);

						program = true;
						any |= Encrypted(whole);
					}
				}
				return any;
			}
			if (!IsProgram(head)) {
				return false;
			}
			long read = head.Length;

			program = true;
			return Encrypted(Commands(head, s, ref read));
		}

		static bool IsProgram(byte[] h) { return h.Length >= 32 && (Little(h, 0) == Magic64 || Little(h, 0) == Magic32); }

		// the header with all its load commands
		static byte[] Commands(byte[] head, Stream s, ref long at)
		{
			long wanted = 32 + (long)Little(head, 20);

			if (wanted <= head.Length || wanted > 4 << 20) {
				return head;
			}
			byte[] rest = Take(s, (int)(wanted - head.Length)), all = new byte[head.Length + rest.Length];

			at += rest.Length;
			Buffer.BlockCopy(head, 0, all, 0, head.Length);
			Buffer.BlockCopy(rest, 0, all, head.Length, rest.Length);
			return all;
		}

		static bool Encrypted(byte[] h)
		{
			long at = Little(h, 0) == Magic64 ? 32 : 28;
			uint count = Little(h, 16);

			for (uint i = 0; i < count && at + 20 <= h.Length; i++) {
				uint command = Little(h, (int)at), size = Little(h, (int)at + 4);

				if (size < 8) {
					break;
				}
				if ((command == EncryptionInfo || command == EncryptionInfo64) && Little(h, (int)at + 16) != 0) {
					return true;
				}
				at += size;
			}
			return false;
		}

		static byte[] Take(Stream s, int most)
		{
			byte[] bytes = new byte[most];
			int got = 0, n;

			while (got < most && (n = s.Read(bytes, got, most - got)) > 0) {
				got += n;
			}
			Array.Resize(ref bytes, got);
			return bytes;
		}

		static void Skip(Stream s, long bytes)
		{
			byte[] waste = new byte[65536];
			int n;

			while (bytes > 0 && (n = s.Read(waste, 0, (int)Math.Min(bytes, waste.Length))) > 0) {
				bytes -= n;
			}
		}

		static uint Little(byte[] b, int at) { return (uint)(b[at] | b[at + 1] << 8 | b[at + 2] << 16 | b[at + 3] << 24); }
		static uint Big(byte[] b, int at) { return (uint)(b[at] << 24 | b[at + 1] << 16 | b[at + 2] << 8 | b[at + 3]); }
	}

	// The strings at the top of a property list, binary or XML
	static class Plist
	{
		public static Dictionary<string, string> Strings(byte[] b)
		{
			Dictionary<string, string> all = new Dictionary<string, string>();

			try {
				if (b.Length > 40 && Encoding.ASCII.GetString(b, 0, 8) == "bplist00") {
					Binary(b, all);
				} else {
					Xml(b, all);
				}
			} catch (IndexOutOfRangeException) {
			} catch (ArgumentException) {
			} catch (System.Xml.XmlException) {
			}
			return all;                     // (what could be read: the file's name stands in for a missing one)
		}

		static void Xml(byte[] b, Dictionary<string, string> all)
		{
			System.Xml.XmlReaderSettings settings = new System.Xml.XmlReaderSettings();
			System.Xml.XmlDocument document = new System.Xml.XmlDocument();

			settings.DtdProcessing = System.Xml.DtdProcessing.Ignore;
			settings.XmlResolver = null;
			document.XmlResolver = null;
			using (System.Xml.XmlReader reader = System.Xml.XmlReader.Create(new MemoryStream(b), settings)) {
				document.Load(reader);
			}
			string key = null;
			System.Xml.XmlNode dict = document.DocumentElement == null ? null : document.DocumentElement.SelectSingleNode("dict");

			for (System.Xml.XmlNode n = dict == null ? null : dict.FirstChild; n != null; n = n.NextSibling) {
				if (n.Name == "key") {
					key = n.InnerText;
				} else if (n.Name == "string" && key != null) {
					all[key] = n.InnerText;
				}
			}
		}

		static void Binary(byte[] b, Dictionary<string, string> all)
		{
			int t = b.Length - 32, offsetBytes = b[t + 6], refBytes = b[t + 7];
			long top = Number(b, t + 16, 8), table = Number(b, t + 24, 8);
			int at = (int)Number(b, table + top * offsetBytes, offsetBytes);
			long count;

			if (b[at] >> 4 != 0xd) {
				return;
			}
			at = Count(b, at, out count);
			for (long i = 0; i < count; i++) {
				string key = Text(b, (int)Number(b, table + Number(b, at + i * refBytes, refBytes) * offsetBytes, offsetBytes));
				string value = Text(b, (int)Number(b, table + Number(b, at + (count + i) * refBytes, refBytes) * offsetBytes, offsetBytes));

				if (key != null && value != null) {
					all[key] = value;
				}
			}
		}

		// Where an object's content begins, and how many there are of it
		static int Count(byte[] b, int at, out long count)
		{
			count = b[at] & 0xf;
			if (count != 0xf) {
				return at + 1;
			}
			int bytes = 1 << (b[at + 1] & 0xf);

			count = Number(b, at + 2, bytes);
			return at + 2 + bytes;
		}

		static string Text(byte[] b, int at)
		{
			long count;
			int kind = b[at] >> 4;

			if (kind != 5 && kind != 6) {
				return null;
			}
			at = Count(b, at, out count);
			return kind == 5 ? Encoding.ASCII.GetString(b, at, (int)count) : Encoding.BigEndianUnicode.GetString(b, at, (int)count * 2);
		}

		static long Number(byte[] b, long at, int bytes)
		{
			long v = 0;

			for (int i = 0; i < bytes; i++) {
				v = v << 8 | b[at + i];
			}
			return v;
		}
	}
}
