#include "pch.h"
#include "CPanelUI.h"
#include "CKeyMgr.h"
#include "CSceneMgr.h"
#include "CTexture.h"
#include "CTimeMgr.h"


CPanelUI::CPanelUI()
	:CUI(false)
{
}

CPanelUI::CPanelUI(CTexture& texture)
    : CPanelUI(texture, RECT{0, 0, static_cast<LONG>(texture.Width()), static_cast<LONG>(texture.Height())})
{
}

CPanelUI::CPanelUI(CTexture& texture, RECT source)
    : CUI(false)
    , m_texture(&texture)
    , m_source(source)
{
}

CPanelUI::CPanelUI(const CPanelUI& source)
    : CUI(source)
    , m_texture(source.m_texture)
    , m_source(source.m_source)
    , m_renderContents(source.m_renderContents)
{
}

void CPanelUI::PlayEntrance()
{
    const Vec2 target = GetPos();
    const float startY = -GetScale().y;
    SetPos(Vec2(target.x, startY));

    m_entrance.Open([this, target, startY, elapsed = 0.f]() mutable
    {
        constexpr float duration = 0.3f;
        elapsed += CTimeMgr::GetInst()->GetfDT();
        const float progress = std::clamp(elapsed / duration, 0.f, 1.f);
        const float eased = progress * progress * (3.f - 2.f * progress);
        SetPos(Vec2(target.x, std::lerp(startY, target.y, eased)));
        return progress >= 1.f;
    });
}

void CPanelUI::SetContentRenderer(std::function<void(HDC, Vec2)> renderContents)
{
    m_renderContents = std::move(renderContents);
}

CPanelUI::~CPanelUI()
{
}

void CPanelUI::update()
{
    if (m_entrance.IsPlaying() && !CSceneMgr::GetInst()->IsLoadingTransitionActive())
    {
        m_entrance.Update();
    }
    CUI::update();
}

void CPanelUI::render(HDC dc)
{
    if (!m_texture)
    {
        CUI::render(dc);
        return;
    }

    const Vec2 pos = GetFinalPos();
    const Vec2 size = GetScale();
    const auto x = static_cast<LONG>(pos.x);
    const auto y = static_cast<LONG>(pos.y);
    const auto width = static_cast<LONG>(size.x);
    const auto height = static_cast<LONG>(size.y);
    m_texture->DrawOutlined(dc, RECT{x, y, x + width, y + height}, m_source);

    if (m_renderContents)
    {
        m_renderContents(dc, pos);
    }
    render_child(dc);
}

void CPanelUI::MouseOn()
{
	if (!m_texture && !m_entrance.IsPlaying() && IsLbtnDown())
	{
		Vec2 vDiff = MOUSE_POS - m_vDragStart;
		
		Vec2 vCurPos = GetPos();
		vCurPos += vDiff;
		SetPos(vCurPos);
		m_vDragStart = MOUSE_POS;
	}
}

void CPanelUI::MouseLbtnDown()
{
	m_vDragStart = MOUSE_POS;
}

void CPanelUI::MouseLbtnUP()
{
}