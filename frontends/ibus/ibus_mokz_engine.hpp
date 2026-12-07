#pragma once

#include <ibus.h>

#include "mokz/engine_runtime.hpp"

#define IBUS_TYPE_MOKZ_ENGINE (ibus_mokz_engine_get_type())
#define IBUS_MOKZ_ENGINE(obj) \
    (G_TYPE_CHECK_INSTANCE_CAST((obj), IBUS_TYPE_MOKZ_ENGINE, IBusMokzEngine))
#define IBUS_MOKZ_ENGINE_CLASS(klass) \
    (G_TYPE_CHECK_CLASS_CAST((klass), IBUS_TYPE_MOKZ_ENGINE, IBusMokzEngineClass))
#define IBUS_IS_MOKZ_ENGINE(obj) \
    (G_TYPE_CHECK_INSTANCE_TYPE((obj), IBUS_TYPE_MOKZ_ENGINE))
#define IBUS_IS_MOKZ_ENGINE_CLASS(klass) \
    (G_TYPE_CHECK_CLASS_TYPE((klass), IBUS_TYPE_MOKZ_ENGINE))
#define IBUS_MOKZ_ENGINE_GET_CLASS(obj) \
    (G_TYPE_INSTANCE_GET_CLASS((obj), IBUS_TYPE_MOKZ_ENGINE, IBusMokzEngineClass))

typedef struct _IBusMokzEngine      IBusMokzEngine;
typedef struct _IBusMokzEngineClass IBusMokzEngineClass;

G_BEGIN_DECLS

GType ibus_mokz_engine_get_type(void);

G_END_DECLS

namespace mokz::ibus_fe {

// プロセス内シングルトン EngineRuntime の初期化（何度呼んでも 1 回のみ辞書を mmap ロード）
bool initSharedEngineRuntime();

// プロセス内シングルトン EngineRuntime を取得する
mokz::EngineRuntime& sharedEngineRuntime();

// 終了時にユーザー学習履歴を安全に保存する
void shutdownSharedEngineRuntime();

} // namespace mokz::ibus_fe
