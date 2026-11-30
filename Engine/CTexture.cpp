#include "pch.h"
#include "CTexture.h"
#include "CCore.h"

CTexture::CTexture()
	: m_hBit(0)
	, m_hdc(0)
	, m_bitInfo{}
{
}

CTexture::~CTexture()
{
	
    if (m_whiteDC)
    {
        DeleteDC(m_whiteDC);
        DeleteObject(m_whiteBitmap);
    }

	DeleteDC(m_hdc);
	DeleteObject(m_hBit);
}

HDC CTexture::GetWhiteDC()
{
    if (m_whiteDC)
        return m_whiteDC;

    const LONG width = m_bitInfo.bmWidth;
    const LONG height = m_bitInfo.bmHeight;
    if (width <= 0 || height <= 0)
        return m_hdc;

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    HDC whiteDC = CreateCompatibleDC(m_hdc);
    if (!whiteDC)
        return m_hdc;

    void* bits = nullptr;
    HBITMAP whiteBitmap = CreateDIBSection(whiteDC, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!whiteBitmap)
    {
        DeleteDC(whiteDC);
        return m_hdc;
    }

    if (!SelectObject(whiteDC, whiteBitmap)
        || !BitBlt(whiteDC, 0, 0, width, height, m_hdc, 0, 0, SRCCOPY)
        || !GdiFlush())
    {
        DeleteDC(whiteDC);
        DeleteObject(whiteBitmap);
        return m_hdc;
    }

    // The 32-bit DIB stores BGR in the low 24 bits. Preserve the magenta color key.
    constexpr DWORD rgbMask = 0x00FFFFFF;
    constexpr DWORD magenta = 0x00FF00FF;
    constexpr DWORD white = 0x00FFFFFF;
    auto* pixels = static_cast<DWORD*>(bits);
    const auto pixelCount = static_cast<std::size_t>(width) * height;
    for (std::size_t i = 0; i < pixelCount; ++i)
        pixels[i] = (pixels[i] & rgbMask) == magenta ? magenta : white;

    m_whiteBitmap = whiteBitmap;
    m_whiteDC = whiteDC;
    return m_whiteDC;
}

void CTexture::Load(const wstring& _strFilePath)
{
	CImage image;
	HRESULT hr = image.Load(_strFilePath.c_str());
	if (SUCCEEDED(hr)) {
		m_hBit = image.Detach(); // CImage 내부의 HBITMAP을 넘긴다
	}
	//m_hBit = (HBITMAP)LoadImage(nullptr, _strFilePath.c_str(), IMAGE_BITMAP
	//	, 0, 0, LR_CREATEDIBSECTION | LR_LOADFROMFILE);
	// 비트맵과 연결할 DC
	m_hdc = CreateCompatibleDC(CCore::GetInst()->GetMainDC());
	
	// 비트맵과 DC 연결

	HBITMAP hPrevBit = (HBITMAP)SelectObject(m_hdc, m_hBit);
	DeleteObject(hPrevBit);
	
	// 비트맵 정보
	GetObject(m_hBit, sizeof(BITMAP), &m_bitInfo);

	
	assert(m_hBit);
}

void CTexture::Create(UINT _iWidth, UINT _iHeight)
{
   HDC maindc = CCore::GetInst()->GetMainDC();
   m_hBit = CreateCompatibleBitmap(maindc, _iWidth, _iHeight);
   m_hdc = CreateCompatibleDC(maindc);

   // Select the new bitmap into the DC and store the old bitmap
   HBITMAP hOldBit = (HBITMAP)SelectObject(m_hdc, m_hBit);

   // Ensure the old bitmap is deleted only if it exists
   if (hOldBit != nullptr)
   {
       DeleteObject(hOldBit);
   }

   // Retrieve bitmap information
   GetObject(m_hBit, sizeof(BITMAP), &m_bitInfo);

   // Assert to ensure the bitmap creation was successful
   assert(m_hBit);
}

