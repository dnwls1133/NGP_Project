#pragma once
#include "CObject.h"
#include "../../Shared/Protocol/ProtocolTypes.h"
class CTexture;
class CSound;
class CPlayer :
    public CObject
{

private:
  //  CTexture*   m_pTex;
    double      dAcc;
    double      dStartAcc;
    int         m_iHp;
    bool        m_bHit;
    int         m_iAtk;
    int         m_iLvl;
    int         m_iBoomb;
    bool        m_clear;
    bool        m_dead;
    PlayerId    m_PlayerId = 0;

    CSound* m_pFireSE;
    CSound* m_pLvUpSE;

public:
    virtual void update();
    void finalupdate() override;
    static std::uint8_t ReadMoveBits();
    void ResetNetworkPosition(Vec2 pos);
    bool ApplyLocalSnapshotPosition(const protocol::ObjectStateRecord& state,
        std::uint32_t tick, float hostElapsed, float interpolationDuration);
    void Simulate(std::uint8_t moveBits, std::uint8_t fireHeld, float dt);
    void SetRespawnInvincible(bool invincible);

    void SetPlayerId(PlayerId id);
    PlayerId GetPlayerId() { return m_PlayerId; }
    protocol::ObjectStateRecord ExportStateRecord(protocol::ObjectId objectId) const;
    protocol::SpawnPayload ExportSpawnPayload(protocol::EventId eventId) const override;

    virtual void render(HDC _dc);

    int getHP() { return m_iHp; }
    int getLv() { return m_iLvl; }
    bool IsAlivePlayer() { return !m_dead && m_iHp > 0; }

    void FullHP() { m_iHp = 3; }
    void SetConfirmedHP(int hp) { m_iHp = hp < 0 ? 0 : hp; }
    void SetConfirmedLevel(std::uint8_t level)
    {
        if (level >= 1 && level <= 5)
            m_iLvl = static_cast<int>(level);
    }
    void setclear() { m_clear = true; }
    void setdead() { m_dead = true; }
    int GetPlayerAtk() { return m_iAtk; }
    void SetPlayerAtk(int _atk) { m_iAtk = _atk; }
    void ApplyItemReward();

    void ApplyConfirmedItemLevel(std::uint8_t level);

    bool isMujeok = false;
private:
    static constexpr float EntryMovementDuration = 3.f;
    std::optional<std::uint32_t> m_localSnapshotTick;
    bool m_predictLocalMovement = false;
    Vec2 m_localPositionError;
    std::uint8_t m_localMoveBits = protocol::MoveBit::NONE;
    float m_localMoveDt = 0.f;
    Vec2 MoveFrom(Vec2 pos, std::uint8_t moveBits, float dt) const;
    void CreateMissile(int type,float _fVec, MISSILE_TYPE _etype);

    virtual void OnCollisionEnter(CCollider* _pOther);

    CLONE(CPlayer);
public:
    CPlayer();
    ~CPlayer();
};



