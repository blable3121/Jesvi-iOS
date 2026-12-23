// The window: choose an IPA, install it.
using System;
using System.Drawing;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;
using System.Windows.Forms;

[assembly: System.Reflection.AssemblyTitle("Note20 App Installer")]
[assembly: System.Reflection.AssemblyVersion("1.0.0.0")]

namespace AppInstaller
{
	class Window : Form
	{
		static readonly Color Good = Color.FromArgb(22, 128, 60), Bad = Color.FromArgb(190, 30, 30), Quiet = Color.FromArgb(95, 95, 95);

		readonly Label phoneLabel = new Label(), appLabel = new Label(), aboutLabel = new Label(), status = new Label();
		readonly Button choose = new Button(), install = new Button();
		readonly ProgressBar bar = new ProgressBar();
		readonly System.Windows.Forms.Timer look = new System.Windows.Forms.Timer();
		PhoneState phone = PhoneState.NotThere;
		Ipa ipa;
		bool busy, looking;

		Window(string file)
		{
			Text = "Note20 App Installer";
			Font = new Font("Segoe UI", 10f);
			AutoScaleDimensions = new SizeF(96f, 96f);
			AutoScaleMode = AutoScaleMode.Dpi;
			ClientSize = new Size(460, 268);
			FormBorderStyle = FormBorderStyle.FixedSingle;
			MaximizeBox = false;
			StartPosition = FormStartPosition.CenterScreen;
			BackColor = Color.White;
			AllowDrop = true;

			Put(phoneLabel, 20, 16, 420, 22);
			Put(appLabel, 20, 54, 280, 28);
			appLabel.Font = new Font("Segoe UI Semibold", 13f);
			appLabel.AutoEllipsis = true;
			Put(aboutLabel, 20, 84, 280, 22);
			aboutLabel.ForeColor = Quiet;
			aboutLabel.AutoEllipsis = true;
			Put(choose, 310, 58, 130, 40);
			choose.Text = "&Choose IPA...";
			Put(bar, 20, 122, 420, 10);
			Put(status, 20, 140, 420, 62);
			Put(install, 20, 210, 420, 42);
			install.Text = "&Install";
			AcceptButton = install;

			choose.Click += delegate { Choose(); };
			install.Click += delegate { Install(); };
			DragEnter += delegate(object s, DragEventArgs e) { e.Effect = !busy && Dropped(e) != null ? DragDropEffects.Copy : DragDropEffects.None; };
			DragDrop += delegate(object s, DragEventArgs e) { Open(Dropped(e)); };
			look.Interval = 2000;
			look.Tick += delegate { Look(); };
			FormClosing += delegate(object s, FormClosingEventArgs e) {
				if (busy && e.CloseReason == CloseReason.UserClosing) {
					e.Cancel = true;
					Say("Wait until it is done.", Quiet);
				}
			};
			Shown += delegate {
				Look();
				look.Start();
				if (file != null) {
					Open(file);
				}
			};
			Refresh(null);
		}

		void Put(Control c, int x, int y, int width, int height)
		{
			c.SetBounds(x, y, width, height);
			Controls.Add(c);
		}

		static string Dropped(DragEventArgs e)
		{
			string[] files = e.Data.GetData(DataFormats.FileDrop) as string[];

			return files != null && files.Length == 1 ? files[0] : null;
		}

		void Say(string text, Color color)
		{
			status.Text = text;
			status.ForeColor = color;
		}

		void Refresh(string app)
		{
			if (app != null) {
				appLabel.Text = app;
			} else if (ipa == null) {
				appLabel.Text = "No app chosen";
				aboutLabel.Text = "Choose an IPA, or drop it here";
			} else {
				appLabel.Text = ipa.Name;
				aboutLabel.Text = (ipa.Version == "" ? "" : "Version " + ipa.Version + ", ") + (ipa.Size + (1 << 20) - 1 >> 20) + " MB";
			}
			switch (phone) {
			case PhoneState.Ready:
				phoneLabel.Text = "\u25CF  Phone is plugged in";
				phoneLabel.ForeColor = Good;
				break;
			case PhoneState.NotRunning:
				phoneLabel.Text = "\u25CF  Phone is plugged in, iOS is not running yet";
				phoneLabel.ForeColor = Color.FromArgb(170, 100, 0);
				break;
			default:
				phoneLabel.Text = "\u25CF  No phone. Plug it in";
				phoneLabel.ForeColor = Bad;
				break;
			}
			choose.Enabled = !busy;
			install.Enabled = !busy && ipa != null && ipa.Locked == null && phone == PhoneState.Ready;
		}

		// (not in the window's own thread: a phone that does not answer would hold it)
		void Look()
		{
			if (busy || looking) {
				return;
			}
			looking = true;
			Work(delegate {
				PhoneState now;

				try {
					now = Installer.Look();
				} catch (PhoneException) {
					now = PhoneState.NotThere;
				}
				return delegate {
					looking = false;
					if (!busy) {
						phone = now;
						Refresh(null);
					}
				};
			});
		}

		void Choose()
		{
			using (OpenFileDialog dialog = new OpenFileDialog()) {
				dialog.Filter = "iPhone apps (*.ipa)|*.ipa|All files|*.*";
				dialog.Title = "Choose an IPA";
				if (dialog.ShowDialog(this) == DialogResult.OK) {
					Open(dialog.FileName);
				}
			}
		}

		void Open(string path)
		{
			if (busy || path == null) {
				return;
			}
			busy = true;
			ipa = null;
			bar.Value = 0;
			aboutLabel.Text = "";
			Refresh("Reading the file...");
			Say("", Quiet);
			Work(delegate {
				Ipa read = null;
				string wrong = null;

				try {
					read = Ipa.Read(path);
				} catch (Exception e) {
					if (!(e is IpaException || e is IOException || e is UnauthorizedAccessException)) {
						throw;
					}
					wrong = e.Message;
				}
				return delegate {
					busy = false;
					ipa = read;
					Refresh(null);
					if (wrong != null) {
						Say(wrong, Bad);
					} else if (read.Locked != null) {
						Say("This IPA is still locked by Apple (encrypted). Only decrypted IPAs work.", Bad);
					} else {
						Say("Decrypted. Ready to install.", Good);
					}
				};
			});
		}

		void Install()
		{
			Ipa what = ipa;

			busy = true;
			Refresh(null);
			Say("Looking for the phone...", Quiet);
			Work(delegate {
				string wrong = null;

				try {
					new Installer(delegate(int percent, string words) {
						BeginInvoke((MethodInvoker)delegate {
							bar.Value = percent;
							Say(words, percent == 100 ? Good : Quiet);
						});
					}).Install(what);
				} catch (Exception e) {
					if (!(e is PhoneException || e is IpaException || e is IOException || e is UnauthorizedAccessException)) {
						throw;
					}
					wrong = e.Message;
				}
				return delegate {
					busy = false;
					if (wrong != null) {
						bar.Value = 0;
						Say(wrong, Bad);
					}
					Refresh(null);
				};
			});
		}

		// WORK in a thread of its own; what it returns is run in the window's
		void Work(Func<MethodInvoker> work)
		{
			Thread thread = new Thread((ThreadStart)delegate {
				MethodInvoker then = work();

				try {
					BeginInvoke(then);
				} catch (InvalidOperationException) {           // (the window has been closed)
				}
			});

			thread.IsBackground = true;
			thread.Start();
		}

		[DllImport("user32.dll")]
		static extern bool SetProcessDPIAware();

		// The window as it looks with FILE (or none) in it, off the screen, as a picture in PNG.
		static void Picture(string png, string file)
		{
			Window window = new Window(file);
			System.Windows.Forms.Timer wait = new System.Windows.Forms.Timer();

			window.StartPosition = FormStartPosition.Manual;
			window.Location = new Point(-4000, -4000);
			window.ShowInTaskbar = false;
			wait.Interval = 500;
			wait.Tick += delegate {
				if (window.busy || window.looking) {
					return;
				}
				wait.Stop();
				using (Bitmap bitmap = new Bitmap(window.Width, window.Height)) {
					window.DrawToBitmap(bitmap, new Rectangle(0, 0, window.Width, window.Height));
					bitmap.Save(png, System.Drawing.Imaging.ImageFormat.Png);
				}
				window.Close();
			};
			window.Shown += delegate { wait.Start(); };
			Application.Run(window);
		}

		// "FILE" opens it in the window. "--picture PNG [FILE]": the window's picture. "--install FILE LOG", "--check FILE LOG": no window, what is said goes to LOG.
		[STAThread]
		static int Main(string[] arguments)
		{
			if (arguments.Length == 3 && (arguments[0] == "--install" || arguments[0] == "--check")) {
				using (StreamWriter log = new StreamWriter(arguments[2])) {
					log.AutoFlush = true;
					try {
						Ipa ipa = Ipa.Read(arguments[1]);

						log.WriteLine("{0} {1} ({2}), {3} bytes, {4}", ipa.Name, ipa.Version, ipa.Identifier, ipa.Size,
						    ipa.Locked == null ? "decrypted" : "ENCRYPTED: " + ipa.Locked);
						if (arguments[0] == "--install") {
							DateTime began = DateTime.Now;

							new Installer(delegate(int percent, string words) {
								log.WriteLine("{0,5:0.0} s {1,3} {2}", (DateTime.Now - began).TotalSeconds, percent, words);
							}).Install(ipa);
						}
						return 0;
					} catch (Exception e) {
						log.WriteLine("FAILED: " + e.Message);
						return 1;
					}
				}
			}
			SetProcessDPIAware();
			Application.EnableVisualStyles();
			Application.SetCompatibleTextRenderingDefault(false);
			if (arguments.Length >= 2 && arguments[0] == "--picture") {
				Picture(arguments[1], arguments.Length > 2 ? arguments[2] : null);
				return 0;
			}
			Application.Run(new Window(arguments.Length == 1 ? arguments[0] : null));
			return 0;
		}
	}
}
