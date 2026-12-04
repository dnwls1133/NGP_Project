#pragma once
#include "CResource.h"

#include <array>
#include <map>
class CTexture :
    public CResource
{
private:
    HDC         m_hdc;
    HBITMAP     m_hBit;
    HDC         m_whiteDC = nullptr;
    HBITMAP     m_whiteBitmap = nullptr;
    HDC         m_blueTintDC = nullptr;
    HBITMAP     m_blueTintBitmap = nullptr;
    struct OutlineFrame
    {
        HDC dc = nullptr;
        HBITMAP bitmap = nullptr;

        OutlineFrame() = default;
        OutlineFrame(const OutlineFrame&) = delete;
        OutlineFrame& operator=(const OutlineFrame&) = delete;
        ~OutlineFrame();
    };

    std::map<std::array<LONG, 6>, OutlineFrame> m_outlineFrames;
  
    BITMAP      m_bitInfo;

    HDC CreateTintedDC(DWORD tintRgb, BYTE opacity, HBITMAP& outBitmap);
    bool CreateOutlineFrame(OutlineFrame& frame, int width, int height, const RECT& source);
public:
    void Load(const wstring& _strFilePath);
    void Create(UINT _iWidth, UINT _iHeight);

    UINT Width() { return m_bitInfo.bmWidth; }
    UINT Height() { return m_bitInfo.bmHeight; }

    HDC GetDC() { return m_hdc; }
    HDC GetWhiteDC();
    HDC GetBlueTintDC();
    void DrawOutline(HDC canvas, const RECT& destination, const RECT& source);
    void DrawOutlined(HDC canvas, const RECT& destination, const RECT& source);
    HBITMAP GetBitmap() { return m_hBit; }
  
public:
    CTexture();
   virtual  ~CTexture();
};

