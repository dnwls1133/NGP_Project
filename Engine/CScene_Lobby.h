#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <optional>
#include <string>

#include "CScene.h"
#include "CSessionMgr.h"

class CMenuItem;
class CTexture;
class CSound;

class CScene_Lobby : public CScene
{
public:
    CScene_Lobby();
    ~CScene_Lobby() override = default;

    virtual void Enter();
    virtual void update();
    virtual void render(HDC _dc);
    virtual void Exit();

    void GetRoomCodeInput(WPARAM character);

private:
    CTexture* m_pBackground;
    CTexture* m_pRoomCodeLogo = nullptr;
    CTexture* m_pWaitPlayerLogo = nullptr;
    CTexture* m_pEnterPlayerLogo = nullptr;
    CTexture* m_pWaitDecisionLogo = nullptr;
    CSound* m_pTheme;

    CMenuItem* m_startButton;
    CMenuItem* m_readyButton;
    CMenuItem* m_backButton;

    HFONT m_hFont;

    std::wstring inputRoomCode;
    bool leavingLobby = false;
    std::optional<bool> requestedReady;
    bool readyAfterJoin = false;

    void SubmitClientAction();
    void SubmitReady(bool ready);
    void SubmitHostStart();
    void RenderPanelContents(HDC dc, Vec2 panelPos, int targetTop);
    void UpdateActionButtons();
    void LogSessionState();
    void ResumeHostWaiting();

#ifdef _DEBUG
    bool hasSessionLog = false;
    network::SessionState loggedState = network::SessionState::Idle;
    bool loggedReady = false;
#endif
};
