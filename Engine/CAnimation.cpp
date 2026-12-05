#include "pch.h"
#include "CAnimation.h"
#include "CAnimator.h"
#include "CTexture.h"
#include "CObject.h"

#include "CTimeMgr.h"
#include "CPathMgr.h"
#include "CResMgr.h"

#include <unordered_map>


CAnimation::CAnimation()
	: m_pAnimator(nullptr)
	, m_pTex(nullptr)
	, m_iCurFrm(0)
	, m_fAccTime(0.f)
	, m_bFinish(false)
{
}

CAnimation::~CAnimation()
{
}

void CAnimation::update()
{
	if (m_bFinish)
		return;

	m_fAccTime += fDT;

	if (m_fAccTime > m_vecFrm[m_iCurFrm].fDuration)
	{

		++m_iCurFrm;
		
		if (m_vecFrm.size() <= m_iCurFrm)
		{
			m_iCurFrm = -1;
			m_bFinish = true;
			m_fAccTime = 0;
			return;
		}

		m_fAccTime = m_fAccTime - m_vecFrm[m_iCurFrm].fDuration;
		
	}
}

void CAnimation::render(HDC dc, bool drawWhite)
{
    if (m_bFinish)
        return;

    const tAnimFrm& frame = m_vecFrm[m_iCurFrm];
    Vec2 renderPos = CCamera::GetInst()->GetRenderPos(m_pAnimator->GetObj()->GetPos());
    renderPos += frame.vOffset;

    const int width = static_cast<int>(frame.vSlicce.x);
    const int height = static_cast<int>(frame.vSlicce.y);
    const POINT dest = {
        static_cast<LONG>(renderPos.x - frame.vSlicce.x / 2.f),
        static_cast<LONG>(renderPos.y - frame.vSlicce.y / 2.f)
    };
    const LONG sourceX = static_cast<LONG>(frame.vLT.x);
    const LONG sourceY = static_cast<LONG>(frame.vLT.y);

    if (m_pAnimator->IsOutlineEnabled())
    {
        m_pTex->DrawOutline(dc, RECT{dest.x, dest.y, dest.x + width, dest.y + height},
            RECT{sourceX, sourceY, sourceX + width, sourceY + height});
    }

    HDC spriteDC = m_pTex->GetDC();
    if (drawWhite)
        spriteDC = m_pTex->GetWhiteDC();
    else if (m_pAnimator->IsBlueTintEnabled())
        spriteDC = m_pTex->GetBlueTintDC();

    TransparentBlt(dc, dest.x, dest.y, width, height,
        spriteDC, sourceX, sourceY, width, height, RGB(255, 0, 255));
}

void CAnimation::Create(CTexture* _pTex, Vec2 _vLT, Vec2 _vSliceSize, Vec2 _vStep, float _fDuration, UINT _iFrameCount)
{
	m_pTex = _pTex;

	tAnimFrm frm = {};
	for (int i = 0; i < _iFrameCount; ++i)
	{
		frm.fDuration = _fDuration;
		frm.vSlicce = _vSliceSize;
		frm.vLT = _vLT + _vStep * i;
		frm.vOffset = Vec2(0.f, 0.f);
		m_vecFrm.push_back(frm);
	}
}

void CAnimation::Save(const wstring& _strRelativePath)
{
    wstring strFilePath = CPathMgr::GetInst()->GetContentPath();
    strFilePath += _strRelativePath;

    FILE* pFile = nullptr;
    _wfopen_s(&pFile,strFilePath.c_str(),L"wb");

    assert(pFile);

   

    //Animation 의 이름을 저장한다. ( 데이터 직렬화 )
    fprintf(pFile, "[Animation_Name]\n");
    string strName = string(m_strName.begin(), m_strName.end());
    fprintf(pFile, strName.c_str());
    //SaveWString(m_strName, pFile);
    fprintf(pFile, "\n");


    // Animation 이 사용하는 텍스쳐
    fprintf(pFile, "[Texture_Name]\n");
    strName = string(m_pTex->GetKey().begin(), m_pTex->GetKey().end());
    fprintf(pFile, strName.c_str());
    fprintf(pFile, "\n");

    fprintf(pFile, "[Textur_ Path]\n");
    strName = string(m_pTex->GetRelativePath().begin(), m_pTex->GetRelativePath().end());
    fprintf(pFile, strName.c_str());
    fprintf(pFile, "\n");
   

    // 프레임 개수
    fprintf(pFile, "[Frame_Count]\n");
    fprintf(pFile, "%d\n", (int)m_vecFrm.size());

    for (size_t i = 0; i < m_vecFrm.size(); ++i)
    {
        fprintf(pFile, "[Frame_Index]\n");
        fprintf(pFile, "%d\n", (int)i);

        fprintf(pFile, "[Left_Top]\n");
        fprintf(pFile, "%d %d\n", (int)m_vecFrm[i].vLT.x, (int)m_vecFrm[i].vLT.y);

        fprintf(pFile, "[Slice_Size]\n");
        fprintf(pFile, "%d %d\n", (int)m_vecFrm[i].vSlicce.x, (int)m_vecFrm[i].vSlicce.y);

        fprintf(pFile, "[Offset]\n");
        fprintf(pFile, "%d %d\n", (int)m_vecFrm[i].vOffset.x, (int)m_vecFrm[i].vOffset.y);

        fprintf(pFile, "[Duration]\n");
        fprintf(pFile, "%f\n", m_vecFrm[i].fDuration);

        fprintf(pFile, "\n\n");
    }

   
  

   fclose(pFile);
}

void CAnimation::Load(const wstring& _strRelativePath)
{
    struct CachedAnimationData
    {
        wstring strName;
        CTexture* pTex = nullptr;
        vector<tAnimFrm> vecFrm;
    };
    static std::unordered_map<wstring, CachedAnimationData> s_animCache;

    auto cachedIt = s_animCache.find(_strRelativePath);
    if (cachedIt != s_animCache.end())
    {
        m_strName = cachedIt->second.strName;
        m_pTex = cachedIt->second.pTex;
        m_vecFrm = cachedIt->second.vecFrm;
        return;
    }

    wstring strFilePath = CPathMgr::GetInst()->GetContentPath();
    strFilePath += _strRelativePath;

    FILE* pFile = nullptr;
    _wfopen_s(&pFile, strFilePath.c_str(), L"rb");
    assert(pFile);
    if (pFile == nullptr)
        return;

    //Animation 의 이름을 읽어온다.
    string str;
    char szBuff[256] = {};
    FScanf(szBuff, pFile);
    FScanf(szBuff, pFile);

    str = szBuff;
    m_strName = wstring(str.begin(), str.end());

    FScanf(szBuff, pFile);
    FScanf(szBuff, pFile);

    str = szBuff;
    wstring strTexKey = wstring(str.begin(), str.end());

    FScanf(szBuff, pFile);
    FScanf(szBuff, pFile);

    str = szBuff;
    wstring strTexPath = wstring(str.begin(), str.end());

    m_pTex = CResMgr::GetInst()->LoadTexture(strTexKey, strTexPath);
    // 프레임 개수
    FScanf(szBuff, pFile);
    int iFrameCount = 0;
    fscanf_s(pFile, "%d", &iFrameCount);

    tAnimFrm frm = {};

    for (int i = 0; i < iFrameCount; ++i)
    {
        POINT pt = {};
        while (true)
        {
            FScanf(szBuff, pFile);


            if (!strcmp("[Frame_Index]", szBuff))
            {
                fscanf_s(pFile, "%d", &pt.x);
            }
            else if (!strcmp("[Left_Top]", szBuff))
            {
                fscanf_s(pFile, "%d", &pt.x);
                fscanf_s(pFile, "%d", &pt.y);
                frm.vLT = pt;
            }
            else if (!strcmp("[Slice_Size]", szBuff))
            {
                fscanf_s(pFile, "%d", &pt.x);
                fscanf_s(pFile, "%d", &pt.y);
                frm.vSlicce = pt;
            }
            else if (!strcmp("[Offset]", szBuff))
            {
                fscanf_s(pFile, "%d", &pt.x);
                fscanf_s(pFile, "%d", &pt.y);
                frm.vOffset = pt;
            }
            else if (!strcmp("[Duration]", szBuff))
            {
                fscanf_s(pFile, "%f", &frm.fDuration);
                break;
               
            }
        }

        m_vecFrm.push_back(frm);
    }

    fclose(pFile);

    s_animCache.emplace(_strRelativePath, CachedAnimationData{ m_strName, m_pTex, m_vecFrm });
}
