#pragma once

#include <Arduino.h>

class DeadlineWebServer;
class FirmwareUpdate;
class Settings;
class WifiMgr;
class SaverImportHandler;
class FirmwareUploadHandler;

class DeviceWeb {
public:
  DeviceWeb(DeadlineWebServer& web, Settings& settings, WifiMgr& wifi, FirmwareUpdate& update);
  void begin();
  void setLanHostname(const String& hostname);
  void setDiagnostics(void (*details)(String&)) { m_diagnostics = details; }
  bool setupPortalVisited() const { return m_setupPortalVisited; }
  void resetSetupVisit() { m_setupPortalVisited = false; }
  const char* code() const { return m_code; }
  bool authorize(bool write);
  void invalidateSessions();
  void appendSecurityForm(String& body, bool expanded, const char* message) const;
  int saveSecurity(const char*& message);  // The settings route authorizes the write first.

private:
  friend class SaverImportHandler;
  friend class FirmwareUploadHandler;
  enum class LoginProtection : uint8_t { Off, On, Unavailable };

  struct Session {
    char token[33]{};
    uint64_t issuedAt = 0;
    uint64_t seenAt = 0;
  };

  DeadlineWebServer& m_web;
  Settings& m_settings;
  WifiMgr& m_wifi;
  FirmwareUpdate& m_update;
  Session m_sessions[4];
  char m_code[7]{};
  uint8_t m_loginFailures = 0;
  uint64_t m_lastFailure = 0;
  LoginProtection m_loginProtection = LoginProtection::Unavailable;
  String m_wifiAttempt;
  String m_lanHost;
  uint64_t m_wifiAttemptAt = 0;
  void (*m_diagnostics)(String&) = nullptr;
  bool m_setupPortalVisited = false;

  bool isApClient();
  String requestHost();
  bool validHost(bool ap);
  bool sameOriginPost(bool ap);
  void loadLoginProtection();
  bool saveLoginProtection(bool enabled);
  bool loginProtectionAvailable();
  int checkLoginCode(const String& code);
  Session* findSession();
  Session& newSession();
  void issueSessionCookie();
  void clearSessionCookie();
  void noCache();
  void redirect(const String& location, int status = 303);
  void sendPage(const char* title, const String& body, bool ap = false, int status = 200,
                const char* refreshPath = nullptr, bool interactiveWifi = false);
  void notice(int status, const char* title, const char* message, const char* back, bool ap = false);
  bool wifiAccess(bool write);
  void loginPage(int status = 200, const char* message = nullptr);
  void login();
  void logout();
  void securityPage();
  void diagnosticsPage();
  void wifiPage();
  void wifiStatus();
  void wifiConnection();
  void wifiConnectionResult(int status, const char* state, const String& ip = String());
  void wifiScanResult();
  void appendWifiProfiles(String& body, bool ap);
  String wifiSummary();
  String wifiHandoff();
  enum class WifiAction { Scan, Connect, Saved, Forget, ForgetAll, Setup, Cancel };
  void wifiAction(WifiAction action);
  void displayPage();
  void saveDisplay();
  void displayActionResult(int status, const char* message, const char* location,
                           const char* errorTitle = nullptr);
  void appendSaver(String& body, const char* id, const char* name, bool builtin);
  void changeSaver(bool remove);
  void sendSaverFile(bool preview);
  bool canAcceptSaverUpload();
  void importSaver(const uint8_t* payload, size_t size, int failure, bool returnRow);
  void updatePage();
  void updateStatus();
  void updateInstallNow();
  void updateAction(bool manual);
  int firmwareUploadAccess(const char*& message);
};
