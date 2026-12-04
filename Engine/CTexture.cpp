#include "pch.h"
#include "CTexture.h"
#include "CCore.h"

namespace
{
    constexpr int OutlineRadius = 3;
    constexpr COLORREF SpriteColorKey = RGB(255, 0, 255);
    constexpr DWORD DibColorKey = 0x00FF00FF;
    constexpr DWORD DibRgbMask = 0x00FFFFFF;
}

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

    if (m_blueTintDC)
    {
        DeleteDC(m_blueTintDC);
        DeleteObject(m_blueTintBitmap);
    }

	DeleteDC(m_hdc);
	DeleteObject(m_hBit);
}

HDC CTexture::GetWhiteDC()
{
    if (!m_whiteDC)
        m_whiteDC = CreateTintedDC(0x00FFFFFF, 255, m_whiteBitmap);
    return m_whiteDC ? m_whiteDC : m_hdc;
}

HDC CTexture::GetBlueTintDC()
{
    constexpr DWORD blueTint = 0x002078FF;
    constexpr BYTE tintOpacity = 140;
    if (!m_blueTintDC)
        m_blueTintDC = CreateTintedDC(blueTint, tintOpacity, m_blueTintBitmap);
    return m_blueTintDC ? m_blueTintDC : m_hdc;
}

HDC CTexture::CreateTintedDC(DWORD tintRgb, BYTE opacity, HBITMAP& outBitmap)
{
    const LONG width = m_bitInfo.bmWidth;
    const LONG height = m_bitInfo.bmHeight;
    if (width <= 0 || height <= 0)
        return nullptr;

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    HDC colorDC = CreateCompatibleDC(m_hdc);
    if (!colorDC)
        return nullptr;

    void* bits = nullptr;
    HBITMAP colorBitmap = CreateDIBSection(colorDC, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!colorBitmap)
    {
        DeleteDC(colorDC);
        return nullptr;
    }

    if (!SelectObject(colorDC, colorBitmap)
        || !BitBlt(colorDC, 0, 0, width, height, m_hdc, 0, 0, SRCCOPY)
        || !GdiFlush())
    {
        DeleteDC(colorDC);
        DeleteObject(colorBitmap);
        return nullptr;
    }

    // The 32-bit DIB stores BGR in the low 24 bits. Preserve the magenta color key.
    auto* pixels = static_cast<DWORD*>(bits);
    const auto pixelCount = static_cast<std::size_t>(width) * height;
    const auto blendChannel = [tintRgb, opacity](DWORD rgb, unsigned shift)
    {
        const DWORD original = (rgb >> shift) & 0xFF;
        const DWORD tint = (tintRgb >> shift) & 0xFF;
        return ((original * (255 - opacity) + tint * opacity + 127) / 255) << shift;
    };

    for (std::size_t i = 0; i < pixelCount; ++i)
    {
        const DWORD rgb = pixels[i] & DibRgbMask;
        if (rgb == DibColorKey)
        {
            pixels[i] = DibColorKey;
            continue;
        }

        pixels[i] = opacity == 255 ? tintRgb
            : blendChannel(rgb, 16) | blendChannel(rgb, 8) | blendChannel(rgb, 0);
    }

    outBitmap = colorBitmap;
    return colorDC;
}

CTexture::OutlineFrame::~OutlineFrame()
{
    if (dc)
        DeleteDC(dc);
    if (bitmap)
        DeleteObject(bitmap);
}

bool CTexture::CreateOutlineFrame(OutlineFrame& frame, int width, int height, const RECT& source)
{
    const int paddedWidth = width + 2 * OutlineRadius;
    const int paddedHeight = height + 2 * OutlineRadius;

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = paddedWidth;
    info.bmiHeader.biHeight = -paddedHeight;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    frame.dc = CreateCompatibleDC(m_hdc);
    if (!frame.dc)
        return false;

    void* bits = nullptr;
    frame.bitmap = CreateDIBSection(frame.dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!frame.bitmap || !SelectObject(frame.dc, frame.bitmap))
        return false;

    auto* pixels = static_cast<DWORD*>(bits);
    const auto pixelCount = static_cast<std::size_t>(paddedWidth) * paddedHeight;
    std::fill_n(pixels, pixelCount, DibColorKey);
    if (!TransparentBlt(frame.dc, OutlineRadius, OutlineRadius, width, height,
        m_hdc, source.left, source.top, source.right - source.left,
        source.bottom - source.top, SpriteColorKey) || !GdiFlush())
        return false;

    // Keep only the horizontal distance to the nearest opaque pixel in each row.
    constexpr unsigned char tooFar = OutlineRadius + 1;
    std::vector<unsigned char> distances(pixelCount, tooFar);
    for (int y = 0; y < paddedHeight; ++y)
    {
        const auto row = static_cast<std::size_t>(y) * paddedWidth;
        int distance = tooFar;
        for (int x = 0; x < paddedWidth; ++x)
        {
            const auto i = row + x;
            distance = (pixels[i] & DibRgbMask) == DibColorKey ? (std::min)(distance + 1, int(tooFar)) : 0;
            distances[i] = static_cast<unsigned char>(distance);
        }
        distance = tooFar;
        for (int x = paddedWidth - 1; x >= 0; --x)
        {
            const auto i = row + x;
            distance = (std::min)(distance + 1, int(distances[i]));
            distances[i] = static_cast<unsigned char>(distance);
        }
    }

    for (int y = 0; y < paddedHeight; ++y)
    {
        const auto row = static_cast<std::size_t>(y) * paddedWidth;
        const int firstRow = (std::max)(0, y - OutlineRadius);
        const int lastRow = (std::min)(paddedHeight - 1, y + OutlineRadius);
        for (int x = 0; x < paddedWidth; ++x)
        {
            const auto i = row + x;
            pixels[i] = DibColorKey;
            if (distances[i] == 0)
                continue;

            for (int neighborY = firstRow; neighborY <= lastRow; ++neighborY)
            {
                const int dx = distances[static_cast<std::size_t>(neighborY) * paddedWidth + x];
                const int dy = neighborY - y;
                if (dx * dx + dy * dy <= OutlineRadius * OutlineRadius)
                {
                    pixels[i] = 0x00000000;
                    break;
                }
            }
        }
    }
    return true;
}

void CTexture::DrawOutline(HDC canvas, const RECT& destination, const RECT& source)
{
    const int width = destination.right - destination.left;
    const int height = destination.bottom - destination.top;
    if (width <= 0 || height <= 0 || source.left < 0 || source.top < 0 ||
        source.right <= source.left || source.bottom <= source.top ||
        source.right > m_bitInfo.bmWidth || source.bottom > m_bitInfo.bmHeight)
        return;

    const std::array<LONG, 6> key{source.left, source.top, source.right, source.bottom, width, height};
    auto [entry, inserted] = m_outlineFrames.try_emplace(key);
    OutlineFrame& frame = entry->second;
    if (inserted && !CreateOutlineFrame(frame, width, height, source))
    {
        m_outlineFrames.erase(entry);
        return;
    }

    const int paddedWidth = width + 2 * OutlineRadius;
    const int paddedHeight = height + 2 * OutlineRadius;
    TransparentBlt(canvas, destination.left - OutlineRadius, destination.top - OutlineRadius,
        paddedWidth, paddedHeight, frame.dc, 0, 0, paddedWidth, paddedHeight, SpriteColorKey);
}

void CTexture::DrawOutlined(HDC canvas, const RECT& destination, const RECT& source)
{
    DrawOutline(canvas, destination, source);
    TransparentBlt(canvas, destination.left, destination.top,
        destination.right - destination.left, destination.bottom - destination.top,
        m_hdc, source.left, source.top, source.right - source.left, source.bottom - source.top,
        SpriteColorKey);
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

