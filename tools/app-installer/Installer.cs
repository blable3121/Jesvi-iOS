// An IPA sent to the phone and installed there: the computer's side of components/installer/appd.m.
using System;
using System.Globalization;
using System.IO;
using System.Text;
using System.Threading;

namespace AppInstaller
{
	enum PhoneState { NotThere, NotRunning, Ready }

	class Installer
	{
		const int NobodyMs = 5000, FullMs = 30000, InstallMs = 16 * 60 * 1000, GoneMs = 30000;

		readonly Action<int, string> show;              // per cent of all of it, and what is being done

		public Installer(Action<int, string> show) { this.show = show; }

		public static PhoneState Look()
		{
			using (Phone phone = Phone.Find(0)) {
				if (phone == null) {
					return PhoneState.NotThere;
				}
				long full;

				return Box(phone, out full) > 0 ? PhoneState.Ready : PhoneState.NotRunning;
			}
		}

		public void Install(Ipa ipa)
		{
			if (ipa.Locked != null) {
				throw new IpaException("This IPA is still locked by Apple (\"" + ipa.Locked + "\" is encrypted). Only decrypted IPAs work.");
			}
			Send(ipa);
			Wait(ipa);
		}

		// The size of the phone's box for pieces of files; 0: iOS does not run, or is still starting
		static long Box(Phone phone, out long full)
		{
			string[] parts = phone.Ask("drop").Split(' ');
			long size = 0;

			full = 0;
			if (parts.Length < 2 || !long.TryParse(parts[0], NumberStyles.HexNumber, CultureInfo.InvariantCulture, out size) ||
			    !long.TryParse(parts[1], NumberStyles.HexNumber, CultureInfo.InvariantCulture, out full)) {
				return 0;
			}
			return size;
		}

		void Send(Ipa ipa)
		{
			using (Phone phone = Phone.Find(NobodyMs))
			using (FileStream file = File.OpenRead(ipa.Path)) {
				long full, box, sent = 0;

				if (phone == null) {
					throw new PhoneException("No phone found. Plug it in and wait for its lock screen.");
				}
				box = Box(phone, out full);
				if (box <= 0) {
					throw new PhoneException("iOS is not running on the phone yet. Wait for its lock screen, then try again.");
				}
				if (phone.Ask("words0").StartsWith("installing")) {
					throw new PhoneException("The phone is still installing another app. Try again when it is done.");
				}
				show(0, "Sending " + ipa.Name + "...");
				byte[] piece = Encoding.ASCII.GetBytes("HKAPP1 " + file.Length + " " + Plain(ipa.Name) + "\n");

				Put(phone, piece, piece.Length);
				Begun(phone);
				piece = new byte[Math.Min(box, 4 << 20)];
				while (sent < file.Length) {
					int n = 0, got;

					while (n < piece.Length && (got = file.Read(piece, n, piece.Length - n)) > 0) {
						n += got;
					}
					if (n == 0) {
						throw new IpaException("The file became shorter while it was read.");
					}
					Put(phone, piece, n);
					sent += n;
					show((int)(sent * 50 / file.Length), "Sending " + ipa.Name + "... " + sent * 100 / file.Length + " %");
				}
			}
		}

		// The phone has made room for the file, or says why not
		static void Begun(Phone phone)
		{
			string words = "";

			for (int waited = 0; waited < 2000; waited += 50) {
				words = phone.Ask("words0");
				if (words.StartsWith("getting")) {
					return;
				}
				Thread.Sleep(50);
			}
			if (words.StartsWith("failed: ")) {
				throw new PhoneException(Sentence(Words(phone).Substring(8)));
			}
		}

		static void Put(Phone phone, byte[] piece, int length)
		{
			for (int waited = 0; !phone.Send(piece, length); waited += 5) {
				if (waited >= FullMs) {
					throw new PhoneException("The phone stopped taking the file. Try again.");
				}
				Thread.Sleep(5);
			}
		}

		void Wait(Ipa ipa)
		{
			int gone = 0;

			show(50, "Installing " + ipa.Name + "...");
			for (int waited = 0; waited < InstallMs; waited += 500) {
				string words = null;

				try {
					using (Phone phone = Phone.Find(2000)) {
						words = phone == null ? null : Words(phone);
					}
				} catch (PhoneException) {
				}
				if (words == null) {
					// (headphones in the port, or a loose cable: the phone goes on without us)
					gone += 2500;
					if (gone >= GoneMs) {
						throw new PhoneException("The phone is gone. It may still finish: look at its home screen.");
					}
				} else if (words.StartsWith("done")) {
					show(100, ipa.Name + " is installed.");
					return;
				} else if (words.StartsWith("failed: ")) {
					throw new PhoneException(Sentence(words.Substring(8)));
				} else {
					int percent;

					gone = 0;
					if (words.StartsWith("installing ") && int.TryParse(words.Substring(11).TrimEnd(' ', '%'), out percent)) {
						show(50 + Math.Max(0, Math.Min(percent, 100)) / 2, "Installing " + ipa.Name + "... " + percent + " %");
					}
				}
				Thread.Sleep(500);
			}
			throw new PhoneException("The phone did not finish. Look at its home screen.");
		}

		// (what the phone says comes in parts of 56 characters)
		static string Words(Phone phone)
		{
			string words = "", part;

			for (int i = 0; i < 3 && (part = phone.Ask("words" + i)) != ""; i++) {
				words += part;
				if (part.Length < 56) {
					break;
				}
			}
			return words;
		}

		static string Plain(string name)
		{
			StringBuilder plain = new StringBuilder();

			foreach (char c in name) {
				plain.Append(c >= ' ' && c <= '~' ? c : '?');
			}
			return plain.Length > 100 ? plain.ToString(0, 100) : plain.ToString();
		}

		static string Sentence(string words) { return words == "" ? "The phone does not say why." : "The phone says: " + words; }
	}
}
