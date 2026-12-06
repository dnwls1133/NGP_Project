#include "Pch.h"
#include "CSceneManual.h"
#include "CCore.h"
#include "CPanelUI.h"
#include "CRankMgr.h"
#include "CMenuItem.h";
#include "CTexture.h"
#include "CSound.h"
#include "CSoundMgr.h"
#include "CResMgr.h"
#include "CColliderMgr.h"

CScene_Manual::CScene_Manual()
{
   
}

CScene_Manual::~CScene_Manual()
{

}

void CScene_Manual::Enter()
{
    m_pBackground = CResMgr::GetInst()->LoadTexture(
        L"Ranking Background",
        L"Texture\\SpriteBackgroundRankings.png"
    );

    auto* panelTexture = CResMgr::GetInst()->LoadTexture(
        L"Manuel Panel",
        L"Texture\\Panels\\SpritePanelManual.png"
    );

    m_pBackButton = new CMenuItem(
        CResMgr::GetInst()->LoadTexture(L"Back Idle", L"Texture\\MenuItems\\GoBack\\SpriteLabelGoBack0.png"),
        CResMgr::GetInst()->LoadTexture(L"Back Hover", L"Texture\\MenuItems\\GoBack\\SpriteLabelGoBack1.png")
    );
    m_pBackButton->SetPos(Vec2(940.0f, 770.0f));
    m_pBackButton->SetScale(Vec2(210.0f, 70.0f));
    m_pBackButton->SetClickedCallBack(
        [](DWORD_PTR, DWORD_PTR) {
            ChangeScene(SCENE_TYPE::TITLE);
        },
        (DWORD_PTR)0, (DWORD_PTR)0
    );
    auto* panel = new CPanelUI(*panelTexture);
    panel->SetPos(Vec2(0.f, 0.f));
    panel->SetScale(CCore::GetInst()->GetResolution());
    panel->AddChild(m_pBackButton);
    panel->PlayEntrance();
    AddObject(panel, GROUP_TYPE::UI);

    m_pTheme = CResMgr::GetInst()->LoadSound(L"Menu Theme", L"Sound\\BGM\\BGM_MenuTheme.mp3");
    CSoundMgr::GetInst()->PlayBGM(m_pTheme, true);
}

void CScene_Manual::render(HDC canvas_)
{
    {
        const Vec2 resolution = CCore::GetInst()->GetResolution();
        const Vec2 position = (Vec2(resolution.x / 2.0f, resolution.y / 2.0f));   // 중심 위치
        const Vec2 scale = (Vec2(resolution.x, resolution.y));    // 출력 크기 (픽셀 단위)

        const int width = m_pBackground->Width();
        const int height = m_pBackground->Height();

        const int drawWidth = static_cast<int>(scale.x);
        const int drawHeight = static_cast<int>(scale.y);

        const int drawX = static_cast<int>(position.x - drawWidth / 2.0f);
        const int drawY = static_cast<int>(position.y - drawHeight / 2.0f);

        // 투명색 지정 (예: RGB(255, 0, 255) - 보라색)
        COLORREF transparentColor = RGB(255, 0, 255);

        TransparentBlt(
            canvas_,
            drawX, drawY,
            drawWidth, drawHeight,              // 출력 크기
            m_pBackground->GetDC(),
            0, 0,
            width, height,                      // 원본 크기
            transparentColor
        );
    }
    CScene::render(canvas_);
}

void CScene_Manual::Exit()
{
    DeleteAll();
    CColliderMgr::GetInst()->Reset();
}
