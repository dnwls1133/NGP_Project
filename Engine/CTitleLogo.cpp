#include "pch.h"
#include "CTitleLogo.h"

#include "CTexture.h"
#include "CResMgr.h"

CTitleLogo::CTitleLogo()
    : CUI(false)
{
    m_pTexture = CResMgr::GetInst()->LoadTexture(L"Logo_Title", L"texture\\Sprite_Logo_Title.png");
}

CTitleLogo::~CTitleLogo()
{

}

float CTitleLogo::GetImageCenterX() const
{
    if (!m_pTexture)
    {
        return GetPos().x + GetScale().x * 0.5f;
    }

    const int drawWidth = static_cast<int>(GetScale().x);
    return GetImageLeft(GetPos().x) + drawWidth * 0.5f;
}

float CTitleLogo::GetOffscreenTopY() const
{
    const float drawHeight = GetScale().y;
    const float sourceHeight = m_pTexture ? static_cast<float>(m_pTexture->Height()) : drawHeight;
    return -(drawHeight + sourceHeight) * 0.5f;
}

int CTitleLogo::GetImageLeft(float positionX) const
{
    const float sourceWidth = static_cast<float>(m_pTexture->Width());
    return static_cast<int>(positionX - (GetScale().x - sourceWidth) * 0.5f);
}

void CTitleLogo::render(HDC canvas_)
{
    if (!m_pTexture)
        return;

    const Vec2 position = GetFinalPos();  // 중심 위치
    const Vec2 scale = GetScale();     // 출력될 크기

    const int width = static_cast<int>(m_pTexture->Width());   // 원본 너비
    const int height = static_cast<int>(m_pTexture->Height());  // 원본 높이

    const int drawX = GetImageLeft(position.x);
    const int drawY = static_cast<int>(position.y - (scale.y - height) / 2.0f);
    const int drawWidth = static_cast<int>(scale.x);
    const int drawHeight = static_cast<int>(scale.y);
    m_pTexture->DrawOutlined(canvas_, RECT{drawX, drawY, drawX + drawWidth, drawY + drawHeight},
        RECT{0, 0, width, height});
}
