#pragma once

class CObject;
class CAnimation;
class CTexture;


class CAnimator
{
private:
	map<wstring, CAnimation*>	m_mapAnim;		// 모든 Animation
	map<wstring, wstring> m_loadedAnimationPaths;
	CAnimation*					m_pCurAnim;		// 현재 재생중인 Animation
	CObject*					m_pOwner;		// Animator 소유 오브젝트
	bool						m_bRepeat;		// 반복재생 여부
    bool m_outlineEnabled = true;
    bool m_blueTintEnabled = false;
public:
	CObject* GetObj() { return m_pOwner; }
    void SetOutlineEnabled(bool enabled) { m_outlineEnabled = enabled; }
    bool IsOutlineEnabled() const { return m_outlineEnabled; }
    void SetBlueTintEnabled(bool enabled) { m_blueTintEnabled = enabled; }
    bool IsBlueTintEnabled() const { return m_blueTintEnabled; }

public:
	void CreateAnimation(const wstring& _strName, CTexture* _pTex, Vec2 _vLT,
		Vec2 _vSliceSize, Vec2 _vStep, float _fDuration,UINT _iFrameCount);
    void LoadAnimation(const wstring& _strRelativePath);
	CAnimation* FindAnimation(const wstring& _strName);
	void Play(const wstring& _strName,bool _bRepeat);

	void update();
	void finalupdate();
	void render(HDC _dc, bool drawWhite = false);

public:
	CAnimator();
	~CAnimator();

	friend class CObject;

};

