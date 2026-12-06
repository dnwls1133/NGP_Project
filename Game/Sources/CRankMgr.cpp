#include "Pch.h"
#include "CRankMgr.h"

#include <cerrno>

#include "CPathMgr.h"

CRankMgr::CRankMgr()
{
    
}

CRankMgr::~CRankMgr()
{

}

void CRankMgr::LoadRanking()
{
    FILE* pFile = nullptr;
    const CPathMgr* pathManager = CPathMgr::GetInst();
    const std::wstring savedPath = std::wstring(pathManager->GetResourcePath()) + L"Ranking.txt";
    if (_wfopen_s(&pFile, savedPath.c_str(), L"rt") == ENOENT)
    {
        constexpr wchar_t DEFAULT_RANKING_DATE_TIME[] = L"2026-12-06 12:00:00";
        m_vecGameRankings = {
            { 100'000, DEFAULT_RANKING_DATE_TIME },
            { 80'000, DEFAULT_RANKING_DATE_TIME },
            { 60'000, DEFAULT_RANKING_DATE_TIME }
        };

        const errno_t createResult = _wfopen_s(&pFile, savedPath.c_str(), L"wtx");
        if (createResult == 0)
        {
            WriteRanking(pFile);
            fclose(pFile);
            return;
        }

        if (createResult != EEXIST || _wfopen_s(&pFile, savedPath.c_str(), L"rt") != 0)
        {
            return;
        }
    }

    m_vecGameRankings.clear();
    if (!pFile)
    {
        return;
    }

    wchar_t szLine[128];

    while (fgetws(szLine, 128, pFile))
    {
        if (wcsncmp(szLine, L"[Record]", 8) == 0)
        {
            int score = 0;
            std::wstring date;

            fgetws(szLine, 128, pFile); // [Score]
            fgetws(szLine, 128, pFile);
            score = _wtoi(szLine);

            fgetws(szLine, 128, pFile); // [Date]
            fgetws(szLine, 128, pFile);
            date = szLine;
            if (!date.empty() && date.back() == L'\n')
                date.pop_back();

            m_vecGameRankings.emplace_back(score, date);
        }
    }

    fclose(pFile);
}

void CRankMgr::SaveRanking()
{
    if (!m_bIsDirty)
        return;

    FILE* pFile = nullptr;
    const std::wstring path = std::wstring(CPathMgr::GetInst()->GetResourcePath()) + L"Ranking.txt";
    _wfopen_s(&pFile, path.c_str(), L"wt");
    if (!pFile) return;

    WriteRanking(pFile);
    fclose(pFile);
}

void CRankMgr::AddRanking()
{
    CurrentRanking.DateTime = GetCurrentDateTimeString();
    m_vecGameRankings.push_back(CurrentRanking);

    std::sort(m_vecGameRankings.begin(), m_vecGameRankings.end(),
        [](const RankingData& a, const RankingData& b) {
            return a.Score > b.Score; // 내림차순
        });

    if (m_vecGameRankings.size() > 3) {
        m_vecGameRankings.resize(3);
    }

    m_bIsDirty = true;

    SaveRanking(); // 파일에 저장

    CurrentRanking.Score = 0; // 그 후 초기화
    CurrentRanking.DateTime = L"";
}

std::wstring CRankMgr::GetCurrentDateTimeString()
{
    std::time_t t = std::time(nullptr);
    std::tm localTime;
    localtime_s(&localTime, &t);

    wchar_t buffer[64];
    // 직접 포맷팅 (wcsftime는 wchar_t 기반)
    wcsftime(buffer, sizeof(buffer) / sizeof(wchar_t), L"%Y-%m-%d %H:%M:%S", &localTime);

    return std::wstring(buffer);
}


void CRankMgr::WriteRanking(std::FILE* rankingFile) const
{
    fwprintf(rankingFile, L"[Ranking_Count]\n");
    fwprintf(rankingFile, L"%d\n\n", static_cast<int>(m_vecGameRankings.size()));

    for (const RankingData& record : m_vecGameRankings)
    {
        fwprintf(rankingFile, L"[Record]\n");
        fwprintf(rankingFile, L"[Score]\n%d\n", record.Score);
        fwprintf(rankingFile, L"[Date]\n%ls\n\n", record.DateTime.c_str());
    }
}
