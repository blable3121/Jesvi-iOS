/* What the Home Screen's Install IPA (sb_installer.m) asks of hakios-appd: one line, answered with tell()'s. */
#define APPD_SOCKET     "/var/run/hakios-appd.sock"
#define APPD_INSTALL    "INSTALL "
#define APPD_CLIENT     "/System/Library/CoreServices/SpringBoard.app/SpringBoard"      /* nobody else is served */
