// 反覆重建的貼圖形狀（nvn_churn.h）單測。期望按檔頭的語義手寫。
#include <stdio.h>
#include "../gfx/nvn/nvn_churn.h"
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("✗ "); printf(__VA_ARGS__); printf("\n"); } } while (0)
int main(void) {
    static nvn_churn c; const uint64_t W = 1000;
    const uint32_t a[3] = {70, 64, 64}, b[3] = {70, 64, 32}; uint64_t ka = nvn_churn_key(a, 3), kb = nvn_churn_key(b, 3);
    CHECK(ka && kb && ka != kb && ka == nvn_churn_key(a, 3), "鍵：同形狀相同、不同形狀不同、不為 0");
    CHECK(!nvn_churn_hot(&c, ka, 10, W), "沒放掉過：不熱");
    nvn_churn_note(&c, ka, 10, W); CHECK(!nvn_churn_hot(&c, ka, 11, W), "放掉一次：不熱");
    nvn_churn_note(&c, ka, 20, W); CHECK(nvn_churn_hot(&c, ka, 21, W), "視窗內兩次：熱");
    CHECK(!nvn_churn_hot(&c, kb, 21, W), "別的形狀不跟著熱");
    CHECK(nvn_churn_hot(&c, ka, 1020, W) && !nvn_churn_hot(&c, ka, 1021, W), "視窗邊界：等於還算、超過就冷");
    nvn_churn_note(&c, ka, 5000, W); CHECK(!nvn_churn_hot(&c, ka, 5001, W), "冷了之後從頭數");
    nvn_churn_note(&c, ka, 5002, W); nvn_churn_note(&c, ka + NVN_CHURN_N, 5003, W);
    CHECK(!nvn_churn_hot(&c, ka, 5004, W) && !nvn_churn_hot(&c, ka + NVN_CHURN_N, 5004, W), "撞位：舊的讓出，新的從一次數起");
    printf("%s t_nvn_churn：%d 項，%d 項不過\n", fails ? "✗" : "✓", checks, fails);
    return fails != 0;
}
