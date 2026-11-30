#pragma once
// Tray icon + menu (status, encoder, connection, device, start with Windows, log, quit).
// Blocks running the message loop until the user quits (sets g_quit).
int runTray();
