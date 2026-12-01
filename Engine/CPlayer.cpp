#include "pch.h"
#include <cmath>
#include "CPlayer.h"

#include "CCore.h"
#include "CSceneMgr.h"
#include "CKeyMgr.h"
#include "CTimeMgr.h"
#include "CPathMgr.h"
#include "CResMgr.h"
#include "CSoundMgr.h"
#include "CSessionMgr.h"


#include "CScene.h"
#include "CScene_Stage01.h"
#include "CMissile.h"


#include "CBackground.h"

#include "CPlayerDead.h"

#include "CTexture.h"
#include "CSound.h"
#include "CCollider.h"
#include "CAnimator.h"
#include "CAnimation.h"

#include "../shared/protocol/ProtocolTypes.h"

CPlayer::CPlayer()
	:dAcc(0.)
	,m_iHp(3)
    ,m_iAtk(2)
    ,dStartAcc(EntryMovementDuration)
    ,m_bHit(false)
    ,m_iLvl(1)
    ,m_iBoomb(1)
    ,m_clear(false)
    ,m_dead(false)
	
{
	//Texture 로딩하기
	//m_pTex = CResMgr::GetInst()->LoadTexture(L"PlayerTex", L"texture\\Player.bmp");
	CreaeteCollider();
	GetCollider()->SetScale(Vec2(10.f, 15.f));
	GetCollider()->SetOffsetPos(Vec2(0.f, 20.f));

    m_pFireSE = CResMgr::GetInst()->LoadSound(L"Player Fire", L"sound\\SE\\SE_FireDanmaku.mp3");
    m_pLvUpSE = CResMgr::GetInst()->LoadSound(L"Player Lv Up", L"sound\\SE\\SE_LevelUp.mp3");

	CTexture* m_pTex = CResMgr::GetInst()->LoadTexture(L"PlayerWalk", L"texture\\Player\\Player_Walk.png");
	CreaeteAnimator();

    GetAnimator()->LoadAnimation(L"animation\\player_walk_left.anim");

	/*GetAnimator()->CreateAnimation(L"Player_walk",m_pTex, Vec2(0.f, 0.f), Vec2(140.f, 140.f), Vec2(140.f, 0.f), 0.05f, 19);
    m_pTex = CResMgr::GetInst()->LoadTexture(L"PlayerInvincible", L"texture\\Player\\Player_Invincible.png");
    GetAnimator()->CreateAnimation(L"Player_Invincible", m_pTex, Vec2(0.f, 0.f), Vec2(140.f, 140.f), Vec2(140.f, 0.f), 0.05f, 20);

    Animation 저장해보기
    GetAnimator()->FindAnimation(L"Player_walk")->Save(L"animation\\player_walk_left.anim");
    GetAnimator()->FindAnimation(L"Player_Invincible")->Save(L"animation\\player_Invincible.anim");*/

    GetAnimator()->Play(L"Player_walk", true);
}

CPlayer::~CPlayer()
{
	
}
std::uint8_t CPlayer::ReadMoveBits()
{
    std::uint8_t moveBits = protocol::MoveBit::NONE;
    if (KEY_HOLD(KEY::UP)) moveBits |= protocol::MoveBit::UP;
    if (KEY_HOLD(KEY::DOWN)) moveBits |= protocol::MoveBit::DOWN;
    if (KEY_HOLD(KEY::LEFT)) moveBits |= protocol::MoveBit::LEFT;
    if (KEY_HOLD(KEY::RIGHT)) moveBits |= protocol::MoveBit::RIGHT;
    return moveBits;
}

void CPlayer::update()
{
    auto& session = CCore::GetInst()->GetSession();
    if (session.GetState() != network::SessionState::Started || session.IsHost()
        || m_PlayerId != session.GetLocalPlayerId() || !m_predictLocalMovement
        || m_clear || !IsAlivePlayer())
        return;

    m_localMoveBits = ReadMoveBits();
    m_localMoveDt = fDT;
}

void CPlayer::finalupdate()
{
    // The stage can switch position modes while processing snapshots after update().
    if (m_predictLocalMovement && m_localMoveDt > 0.f && !m_clear && IsAlivePlayer())
    {
        constexpr float correctionTime = 0.15f;
        const float weight = 1.f - std::exp(-m_localMoveDt / correctionTime);
        const Vec2 correction = m_localPositionError * weight;
        SetPos(MoveFrom(GetPos(), m_localMoveBits, m_localMoveDt) + correction);
        m_localPositionError = m_localPositionError - correction;
    }
    m_localMoveDt = 0.f;
    CObject::finalupdate();
}

void CPlayer::ResetNetworkPosition(Vec2 pos)
{
    ResetSnapshotPosition();
    m_localSnapshotTick.reset();
    m_predictLocalMovement = false;
    m_localMoveDt = 0.f;
    m_localPositionError = Vec2();
    SetPos(pos);
}

bool CPlayer::ApplyLocalSnapshotPosition(const protocol::ObjectStateRecord& state,
    std::uint32_t tick, float hostElapsed, float interpolationDuration)
{
    if (m_localSnapshotTick && tick <= *m_localSnapshotTick)
        return false;

    m_localSnapshotTick = tick;
    const Vec2 target(state.pos.x / 100.f, state.pos.y / 100.f);
    const bool predict = state.alive && state.fsmState == 0
        && hostElapsed >= EntryMovementDuration;
    if (predict != m_predictLocalMovement)
    {
        ResetSnapshotPosition();
        m_localMoveDt = 0.f;
    }
    m_predictLocalMovement = predict;

    if (predict)
    {
        const Vec2 current = GetPos();
        m_localPositionError = Vec2(target.x - current.x, target.y - current.y);
    }
    else
        ApplySnapshotPosition(target, tick, state.alive ? interpolationDuration : 0.f);

    return true;
}

Vec2 CPlayer::MoveFrom(Vec2 pos, std::uint8_t moveBits, float dt) const
{
    const auto* back = CSceneMgr::GetInst()->GetCurScene()->GetBackground();
    Vec2 vBackpos = back->GetPos();
    Vec2 vBackScale = back->GetScale();
    if ((moveBits & protocol::MoveBit::UP) != 0
        && pos.y >= vBackpos.y - vBackScale.y / 2.f)
        pos.y -= 300.f * dt;
    if ((moveBits & protocol::MoveBit::DOWN) != 0
        && pos.y <= vBackpos.y + vBackScale.y / 2.f)
        pos.y += 300.f * dt;
    if ((moveBits & protocol::MoveBit::LEFT) != 0
        && pos.x >= vBackpos.x - vBackScale.x / 2.f)
        pos.x -= 300.f * dt;
    if ((moveBits & protocol::MoveBit::RIGHT) != 0
        && pos.x <= vBackpos.x + vBackScale.x / 2.f)
        pos.x += 300.f * dt;
    return pos;
}

void CPlayer::Simulate(std::uint8_t moveBits, std::uint8_t fireHeld, float dt)
{
    Vec2 vPos = GetPos();
    if (!m_clear && IsAlivePlayer())
    {
        if (dStartAcc > 0.f)
        {
            dStartAcc -= dt;
            vPos.y -= 100.f * dt;
            SetPos(vPos);
        }
        else if (m_bHit)
        {
            dAcc += dt;
            if (dAcc < 1.5f) {
                vPos.y -= 300.f * dt;
            }
            else {
                vPos = MoveFrom(vPos, moveBits, dt);
            }

            if (dAcc > 2.f) {
                dAcc = 0;
                SetRespawnInvincible(false);
                SetCollideron();
            }
            SetPos(vPos);
        }
        else {
            vPos = MoveFrom(vPos, moveBits, dt);

            if (fireHeld != 0)
            {
                dAcc += dt;
                if (dAcc > 0.15f)
                {
                    dAcc -= 0.15f;
                    switch (m_iLvl)
                    {
                    case 1:
                        CreateMissile(0, 1500.f, MISSILE_TYPE::LVL1);
                        break;
                    case 2:
                        CreateMissile(0, 1500.f, MISSILE_TYPE::LVL1);
                        CreateMissile(1, 1500.f, MISSILE_TYPE::LVL1);
                        CreateMissile(2, 1500.f, MISSILE_TYPE::LVL1);
                        CreateMissile(3, 1500.f, MISSILE_TYPE::LVL4);
                        CreateMissile(4, 1500.f, MISSILE_TYPE::LVL4);
                        break;
                    case 3:
                        CreateMissile(0, 1700.f, MISSILE_TYPE::LVL2);
                        CreateMissile(0, 1700.f, MISSILE_TYPE::LVL2);
                        CreateMissile(1, 1700.f, MISSILE_TYPE::LVL5);
                        CreateMissile(2, 1700.f, MISSILE_TYPE::LVL5);
                        CreateMissile(3, 1700.f, MISSILE_TYPE::LVL5);
                        CreateMissile(4, 1700.f, MISSILE_TYPE::LVL5);
                        break;
                    case 4:
                        CreateMissile(0, 1700.f, MISSILE_TYPE::LVL3);
                        CreateMissile(1, 1700.f, MISSILE_TYPE::LVL6);
                        CreateMissile(2, 1700.f, MISSILE_TYPE::LVL6);
                        CreateMissile(3, 1700.f, MISSILE_TYPE::LVL6);
                        CreateMissile(4, 1700.f, MISSILE_TYPE::LVL6);
                        CreateMissile(5, 1700.f, MISSILE_TYPE::LVL6);
                        CreateMissile(6, 1700.f, MISSILE_TYPE::LVL6);
                        break;
                    case 5:
                        CreateMissile(1, 1700.f, MISSILE_TYPE::LVL3);
                        CreateMissile(2, 1700.f, MISSILE_TYPE::LVL3);
                        CreateMissile(0, 1700.f, MISSILE_TYPE::LVL3);
                        CreateMissile(3, 1700.f, MISSILE_TYPE::LVL6);
                        CreateMissile(4, 1700.f, MISSILE_TYPE::LVL6);
                        CreateMissile(5, 1700.f, MISSILE_TYPE::LVL6);
                        CreateMissile(6, 1700.f, MISSILE_TYPE::LVL6);
                        CreateMissile(7, 1700.f, MISSILE_TYPE::LVL6);
                        CreateMissile(8, 1700.f, MISSILE_TYPE::LVL6);
                        break;
                    }
                    CSoundMgr::GetInst()->PlaySE(m_pFireSE);
                }
            }
            SetPos(vPos);
        }
    }
    else if (m_clear) {
        vPos.y -= 300.f * dt;
        SetPos(vPos);
    }
}

void CPlayer::SetPlayerId(PlayerId id)
{
    m_PlayerId = id;
    if (auto* animator = GetAnimator())
        animator->SetBlueTintEnabled(id == 1);
}

void CPlayer::SetRespawnInvincible(bool invincible)
{
    if (m_bHit == invincible)
        return;

    m_bHit = invincible;
    if (invincible)
    {
        GetAnimator()->LoadAnimation(L"animation\\player_Invincible.anim");
        GetAnimator()->Play(L"Player_Invincible", true);
    }
    else
    {
        GetAnimator()->Play(L"Player_walk", true);
    }
}

protocol::ObjectStateRecord CPlayer::ExportStateRecord(protocol::ObjectId objectId) const
{
    protocol::ObjectStateRecord rec{};
    rec.objectId = objectId;
    rec.kind = protocol::NetObjectKind::PLAYER;
    rec.subType = static_cast<std::uint8_t>(m_iLvl);
    rec.alive = (!m_dead && m_iHp > 0) ? 1 : 0;
    rec.fsmState = m_clear ? 2 : ((!m_dead && m_bHit) ? 1 : 0);
    rec.pos.x = static_cast<std::int32_t>(m_vPos.x * 100.f);
    rec.pos.y = static_cast<std::int32_t>(m_vPos.y * 100.f);
    rec.hp = m_iHp;
    rec.maxHp = 3;
    return rec;
}

protocol::SpawnPayload CPlayer::ExportSpawnPayload(protocol::EventId eventId) const
{
    protocol::SpawnPayload spawn{};
    spawn.eventId = eventId;
    spawn.objectId = GetObjectId();
    spawn.kind = protocol::NetObjectKind::PLAYER;
    spawn.subType = static_cast<std::uint8_t>(m_iLvl);
    spawn.ownerPlayerId = m_PlayerId;
    spawn.pos.x = static_cast<std::int32_t>(GetPos().x * 100.f);
    spawn.pos.y = static_cast<std::int32_t>(GetPos().y * 100.f);
    spawn.hp = m_iHp;
    spawn.damage = m_iAtk;
    return spawn;
}

void CPlayer::render(HDC _dc)
{
	/*int iWidith = (int)m_pTex->Width();
	int iHeight = (int)m_pTex->Height();
	Vec2 vPos = GetPos();*/

	//BitBlt(_dc, int(vPos.x - (float)(iWidith / 2))
	//	, int(vPos.y - (float)(iHeight / 2))
	//	, iWidith, iHeight
	//	, m_pTex->GetDC()
	//	, 0, 0, SRCCOPY);

	//TransparentBlt(_dc
	//	, int(vPos.x - (float)(iWidith / 2))
	//	, int(vPos.y - (float)(iHeight / 2))
	//	, iWidith, iHeight
	//	, m_pTex->GetDC()
	//	, 0, 0, iWidith, iHeight
	//	, RGB(255, 0, 255)); // 색상을 무시하고 나머지 복사해라

    if (m_dead)
        return;
	component_render(_dc);
   /* CTexture* pTex  = CResMgr::GetInst()->LoadTexture(L"M4Tex", L"texture\\Player_Walk_A.png");

    Vec2 vPos = GetPos();
    vPos = CCamera::GetInst()->GetRenderPos(vPos);

    float width = (float)pTex->Width();
    float height = (float)pTex->Height();

    BLENDFUNCTION bf = {};

    bf.BlendOp = AC_SRC_OVER;
    bf.BlendFlags = 0;
    bf.AlphaFormat = AC_SRC_ALPHA;
    bf.SourceConstantAlpha = 255;

    AlphaBlend(_dc
        , int(vPos.x - width / 2.f)
        , int(vPos.y - height / 2.f)
        , width, height
        , pTex->GetDC()
        , 0, 0, width, height
        , bf);*/
}



void CPlayer::CreateMissile(int type,  float _fVec,MISSILE_TYPE _eType)
{
	Vec2 vMissilePos = GetPos();
	vMissilePos.y -= GetScale().y / 2.f;
	switch (type)
	{
	case 1:
	{
		vMissilePos.x -= 20.f;
        vMissilePos.y += 20.f;
	}
		break;
	case 2:
	{
		vMissilePos.x += 20.f;
        vMissilePos.y += 20.f;
	}
		break;
    case 3:
    {
        vMissilePos.x -= 35.f;
        vMissilePos.y += 40.f;
    }
    break;
    case 4:
    {
        vMissilePos.x += 35.f;
        vMissilePos.y += 40.f;
    }
    break;
    case 5:
    {
        vMissilePos.x += 50.f;
        vMissilePos.y += 60.f;
    }
    break;
    case 6:
    {
        vMissilePos.x -= 50.f;
        vMissilePos.y += 60.f;
    }
    break;
    case 7:
    {
        vMissilePos.x += 65.f;
        vMissilePos.y += 80.f;
    }
    break;
    case 8:
    {
        vMissilePos.x -= 65.f;
        vMissilePos.y += 80.f;
    }
    break;
	}
	// Missile Object
	CMissile* pMissile = new CMissile;
	pMissile->init(GROUP_TYPE::PROJ_PLAYER);
	pMissile->SetPos(vMissilePos);
	pMissile->SetScale(Vec2(25.f, 25.f));
	pMissile->SetDir(Vec2(0.f,1.f));
    pMissile->ChangemType(_eType);
	pMissile->SetVec(_fVec);
	pMissile->SetType(0);
    pMissile->SetOwnerPlayerId(m_PlayerId);
    pMissile->SetDamage(m_iAtk);
    pMissile->SetName(L"Missile_Player");
    

	CreateObject(pMissile,GROUP_TYPE::PROJ_PLAYER);
}

void CPlayer::ApplyItemReward()
{
    CSoundMgr::GetInst()->PlaySE(m_pLvUpSE);
    if (m_iLvl < 5)
    {
        m_iLvl += 1;
    }
    else
    {
        CRankMgr::GetInst()->CurrentRanking.Score += 100;
    }
}

void CPlayer::ApplyConfirmedItemLevel(std::uint8_t level)
{
    m_iLvl = static_cast<int>(level);
    CSoundMgr::GetInst()->PlaySE(m_pLvUpSE);
}

void CPlayer::OnCollisionEnter(CCollider* _pOther)
{
    if (m_dead || m_iHp <= 0)
        return;

	CObject* pOtherObj = _pOther->GetObj();
  
	if (pOtherObj->GetName() == L"MsMissile" && m_bHit == false)
	{
        if (isMujeok)
            return;

        CPlayerDead* pDead = new CPlayerDead;
        pDead->SetPos(GetPos());
        CreateObject(pDead, GROUP_TYPE::DEAD_PLAYER);

        --m_iHp;
        m_iLvl = 1;
        m_iBoomb = 1;
        Vec2 vPos = GetPos();
        vPos.y = 1200.f;
        SetPos(vPos);
        SetCollideroff();

        if (m_iHp <= 0) {
            m_iHp = 0;
            m_dead = true;
            SetRespawnInvincible(false);
        }
        else {
            SetRespawnInvincible(true);
        }
	}

    // 아이템 보상은 CItem의 단일 획득자 확정 경로에서만 적용합니다.
    if (pOtherObj->GetName() == L"Monster")
    {
        if (isMujeok)
            return;

        if (m_iLvl > 1)
        {
            m_iLvl -= 1;
        }
    }
}





