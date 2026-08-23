/*
 * panfrost_mtcmos_shim.c — pequeno acréscimo ao probe do driver
 * Panfrost pra aceitar ligar energia via clocks mtcmos_* quando
 * power-domains não existir no device tree (caso do MT6771 e
 * provavelmente outros chips MediaTek com o mesmo padrão).
 *
 * Isso NÃO reescreve o Panfrost -- é um pedaço pequeno adicionado
 * na função de probe existente, que já tenta power-domains hoje.
 * A mudança: se power-domains não existir, cai pra esse caminho
 * alternativo em vez de falhar.
 *
 * Local real no código-fonte do kernel:
 *   drivers/gpu/drm/panfrost/panfrost_device.c
 *   (função panfrost_device_init, ou similar dependendo da versão)
 */

#include <linux/clk.h>
#include <linux/pm_domain.h>

#define MAX_MTCMOS_CLOCKS 8

struct panfrost_mtcmos_power {
	struct clk *clocks[MAX_MTCMOS_CLOCKS];
	int num_clocks;
};

/*
 * panfrost_try_mtcmos_power_init — procura clocks cujo nome comece
 * com "mtcmos_" no device tree do dispositivo. Se achar, assume
 * que esse chip usa o padrão MediaTek (energia-como-clock) em vez
 * de power-domains formal.
 *
 * Retorna 0 se achou e preparou os clocks, -ENODEV se esse
 * dispositivo não usa esse padrão (deixa o caminho normal de
 * power-domains seguir como já era).
 */
static int panfrost_try_mtcmos_power_init(struct device *dev,
					    struct panfrost_mtcmos_power *mp)
{
	struct device_node *np = dev->of_node;
	int count = of_property_count_strings(np, "clock-names");
	int i, found = 0;

	if (count <= 0)
		return -ENODEV;

	for (i = 0; i < count && found < MAX_MTCMOS_CLOCKS; i++) {
		const char *name;

		if (of_property_read_string_index(np, "clock-names", i, &name))
			continue;

		if (strncmp(name, "mtcmos_", 7) != 0)
			continue;

		mp->clocks[found] = devm_clk_get(dev, name);
		if (IS_ERR(mp->clocks[found])) {
			dev_err(dev, "falha ao pegar clock mtcmos '%s': %ld\n",
				name, PTR_ERR(mp->clocks[found]));
			return PTR_ERR(mp->clocks[found]);
		}
		found++;
	}

	if (found == 0)
		return -ENODEV; /* não é esse padrão, segue o fluxo normal */

	mp->num_clocks = found;
	dev_info(dev, "usando padrão mtcmos_* pra energia da GPU (%d clocks)\n", found);
	return 0;
}

/*
 * panfrost_mtcmos_power_on / power_off — liga/desliga os clocks na
 * ordem em que apareceram no device tree. A ordem importa: no
 * mt6771.dts confirmado, é async -> mfg -> core0 -> core1 -> 2d
 * (documentar isso claramente pra quem for portar outro chip MTK).
 */
static int panfrost_mtcmos_power_on(struct panfrost_mtcmos_power *mp)
{
	int i, ret;

	for (i = 0; i < mp->num_clocks; i++) {
		ret = clk_prepare_enable(mp->clocks[i]);
		if (ret)
			goto unwind;
	}
	return 0;

unwind:
	while (--i >= 0)
		clk_disable_unprepare(mp->clocks[i]);
	return ret;
}

static void panfrost_mtcmos_power_off(struct panfrost_mtcmos_power *mp)
{
	int i;

	/* desliga na ordem inversa de como ligou */
	for (i = mp->num_clocks - 1; i >= 0; i--)
		clk_disable_unprepare(mp->clocks[i]);
}

/*
 * INTEGRAÇÃO no probe existente do panfrost_device.c (pseudocódigo
 * do ponto de encaixe, não é o arquivo inteiro):
 *
 *   ret = panfrost_pm_domain_init(pfdev);   // caminho normal (já existe)
 *   if (ret == -ENODEV) {
 *       ret = panfrost_try_mtcmos_power_init(dev, &pfdev->mtcmos);
 *       if (ret == 0)
 *           pfdev->use_mtcmos = true;
 *   }
 *   ...
 *   if (pfdev->use_mtcmos)
 *       panfrost_mtcmos_power_on(&pfdev->mtcmos);
 *   else
 *       panfrost_pm_domain_power_on(pfdev);  // caminho normal
 */
