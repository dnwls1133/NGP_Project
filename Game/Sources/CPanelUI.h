#pragma once
#include "CUI.h"
#include "CTransitionBase.h"

class CTexture;

class CPanelUI :
    public CUI
{
private:
    class EntranceTransition final : public CTransitionBase
    {
        void Render(HDC) override {}
    };

    Vec2 m_vDragStart{};
    CTexture* m_texture = nullptr;
    RECT m_source{};
    std::function<void(HDC, Vec2)> m_renderContents;
    EntranceTransition m_entrance;
public:
    virtual void update();
    virtual void render(HDC _dc);

    virtual void MouseOn();
    virtual void MouseLbtnDown();
    virtual void MouseLbtnUP();

    CLONE(CPanelUI);
public:
    CPanelUI();
    explicit CPanelUI(CTexture& texture);
    CPanelUI(CTexture& texture, RECT source);
    CPanelUI(const CPanelUI& source);

    void PlayEntrance();
    void SetContentRenderer(std::function<void(HDC, Vec2)> renderContents);
    ~CPanelUI();
};

