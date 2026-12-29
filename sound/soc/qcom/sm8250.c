// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2020, Linaro Limited

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of_device.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <linux/soundwire/sdw.h>
#include <sound/jack.h>
#include <linux/input-event-codes.h>
#include "qdsp6/q6afe.h"
#include "common.h"
#include "sdw.h"

#define DRIVER_NAME		"sm8250"
#define MI2S_BCLK_RATE		1536000

/*
 * TDM framing: two 16-bit slots per frame, one per amplifier, with the frame
 * sync active low. 16 bits because that is what the CS35L41 pair on
 * sm8250-xiaomi-alioth is wired for, and the slot width also fixes the
 * backend sample format -- see sm8250_be_hw_params_fixup().
 */
#define TDM_MAX_SLOTS		8
#define TDM_SLOTS		2
#define TDM_SLOT_WIDTH		16
#define TDM_SLOT_MASK		0x3

static bool sm8250_is_tdm_dai(int id)
{
	switch (id) {
	case PRIMARY_TDM_RX_0 ... QUINARY_TDM_TX_7:
		return true;
	default:
		return false;
	}
}

struct sm8250_snd_data {
	bool stream_prepared[AFE_PORT_MAX];
	struct snd_soc_card *card;
	struct sdw_stream_runtime *sruntime[AFE_PORT_MAX];
	struct snd_soc_jack jack;
	bool jack_setup;
};

static int sm8250_snd_init(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	return qcom_snd_wcd_jack_setup(rtd, &data->jack, &data->jack_setup);
}

static int sm8250_be_hw_params_fixup(struct snd_soc_pcm_runtime *rtd,
				     struct snd_pcm_hw_params *params)
{
	struct snd_interval *rate = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_mask *fmt = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);

	rate->min = rate->max = 48000;
	channels->min = channels->max = 2;
	snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S16_LE);

	return 0;
}

/*
 * Hand the codecs on an MI2S/TDM link the bit clock we are about to put on
 * the wire. A codec whose PLL has to lock to SCLK cannot derive the frame
 * clock from the sample rate, so without this it does not know what it is
 * being fed; the CS35L41, for one, then never reaches PUP_DONE and its
 * power-up times out with -ETIMEDOUT while the stream runs on, silently.
 */
static void sm8250_codec_set_bclk(struct snd_soc_pcm_runtime *rtd,
				  unsigned int bclk)
{
	struct snd_soc_dai *codec_dai;
	int i, ret;

	for_each_rtd_codec_dais(rtd, i, codec_dai) {
		/*
		 * clk_id 0 is "the bit clock" for every codec that takes one
		 * here (CS35L41_CLKID_SCLK is 0); -ENOTSUPP just means this
		 * codec does not need telling, which is not an error.
		 */
		ret = snd_soc_component_set_sysclk(codec_dai->component, 0, 0,
						   bclk, SND_SOC_CLOCK_IN);
		if (ret < 0 && ret != -ENOTSUPP)
			dev_warn(codec_dai->dev,
				 "cannot set component sysclk to %u: %d\n",
				 bclk, ret);

		ret = snd_soc_dai_set_sysclk(codec_dai, 0, bclk,
					     SND_SOC_CLOCK_IN);
		if (ret < 0 && ret != -ENOTSUPP)
			dev_warn(codec_dai->dev,
				 "cannot set DAI sysclk to %u: %d\n",
				 bclk, ret);
	}
}

static int sm8250_snd_startup(struct snd_pcm_substream *substream)
{
	unsigned int fmt = SND_SOC_DAIFMT_BP_FP;
	unsigned int codec_dai_fmt = SND_SOC_DAIFMT_BC_FC;
	struct snd_soc_pcm_runtime *rtd = substream->private_data;
	struct snd_soc_dai *cpu_dai = asoc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai = asoc_rtd_to_codec(rtd, 0);

	switch (cpu_dai->id) {
	case TERTIARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_TER_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		sm8250_codec_set_bclk(rtd, MI2S_BCLK_RATE);
		break;
	case TERTIARY_TDM_RX_0:
		/*
		 * DSP_A because qcom,tdm-data-delay is 1 -- data starts one
		 * bit clock after the frame sync -- and NB_IF because
		 * qcom,tdm-invert-sync is 1, so the pulse the codec has to
		 * frame on is active low.
		 */
		codec_dai_fmt |= SND_SOC_DAIFMT_DSP_A | SND_SOC_DAIFMT_NB_IF;
		{
			unsigned int bclk = TDM_SLOTS * TDM_SLOT_WIDTH * 48000;
			int i;

			snd_soc_dai_set_sysclk(cpu_dai,
				Q6AFE_LPASS_CLK_ID_TER_TDM_IBIT,
				bclk, SNDRV_PCM_STREAM_PLAYBACK);
			snd_soc_dai_set_fmt(cpu_dai, fmt);
			/*
			 * Every codec on the bus, not just the first: a TDM link is
			 * shared, and a second amplifier left at its reset default
			 * frames on the wrong edge and reads a slot that is not
			 * where its channel is.
			 */
			for_each_rtd_codec_dais(rtd, i, codec_dai)
				snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
			sm8250_codec_set_bclk(rtd, bclk);
		}
		break;
	default:
		break;
	}
	return 0;
}

static int sm8250_snd_hw_params(struct snd_pcm_substream *substream,
				struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = substream->private_data;
	struct snd_soc_dai *cpu_dai = asoc_rtd_to_cpu(rtd, 0);
	struct sm8250_snd_data *pdata = snd_soc_card_get_drvdata(rtd->card);

	/*
	 * A TDM backend needs its framing spelled out per stream, and nothing
	 * else does it: q6tdm_set_tdm_slot() is the only writer of
	 * nslots_per_frame and slot_width, so without the calls below q6afe
	 * hands the ADSP a port config of zero slots of zero bits and the ADSP
	 * refuses the port:
	 *
	 *   qcom-q6afe: AFE enable for port 0x9020 failed -22
	 *   q6afe-dai: ASoC error (-22): at snd_soc_dai_prepare() on TERTIARY_TDM_RX_0
	 */
	if (sm8250_is_tdm_dai(cpu_dai->id)) {
		/*
		 * The CPU dai's channel map is a byte offset into the TDM frame,
		 * not a slot index: q6tdm_set_channel_map() copies these straight
		 * into the slot-mapping parameter the ADSP gets. An offset that
		 * does not land on a slot boundary is rejected outright. The
		 * codecs below get slot *indices* instead, because that is what
		 * cs35l41_set_channels() writes into SP_FRAME_RX_SLOT.
		 */
		unsigned int slot_offset[TDM_MAX_SLOTS];
		struct snd_soc_dai *codec_dai;
		unsigned int rx_slot;
		int i, ret;

		for (i = 0; i < TDM_MAX_SLOTS; i++)
			slot_offset[i] = i * (TDM_SLOT_WIDTH / 8);

		ret = snd_soc_dai_set_tdm_slot(cpu_dai, 0, TDM_SLOT_MASK,
					       TDM_SLOTS, TDM_SLOT_WIDTH);
		if (ret) {
			dev_err(rtd->dev, "cannot set cpu TDM slots: %d\n", ret);
			return ret;
		}

		ret = snd_soc_dai_set_channel_map(cpu_dai, 0, NULL, 2, slot_offset);
		if (ret) {
			dev_err(rtd->dev, "cannot set cpu channel map: %d\n", ret);
			return ret;
		}

		/*
		 * One slot per codec in dai-link order, so two amplifiers sharing
		 * the bus play different channels instead of both reading slot 0.
		 */
		for_each_rtd_codec_dais(rtd, i, codec_dai) {
			if (i >= 2)
				break;

			ret = snd_soc_dai_set_tdm_slot(codec_dai, 0, TDM_SLOT_MASK,
						       TDM_SLOTS, TDM_SLOT_WIDTH);
			if (ret && ret != -ENOTSUPP) {
				dev_err(rtd->dev, "cannot set %s TDM slots: %d\n",
					codec_dai->name, ret);
				return ret;
			}

			rx_slot = i;
			ret = snd_soc_dai_set_channel_map(codec_dai, 0, NULL,
							  1, &rx_slot);
			if (ret && ret != -ENOTSUPP) {
				dev_err(rtd->dev, "cannot set %s channel map: %d\n",
					codec_dai->name, ret);
				return ret;
			}
		}
	}

	return qcom_snd_sdw_hw_params(substream, params, &pdata->sruntime[cpu_dai->id]);
}

static int sm8250_snd_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = substream->private_data;
	struct snd_soc_dai *cpu_dai = asoc_rtd_to_cpu(rtd, 0);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct sdw_stream_runtime *sruntime = data->sruntime[cpu_dai->id];

	return qcom_snd_sdw_prepare(substream, sruntime,
				    &data->stream_prepared[cpu_dai->id]);
}

static int sm8250_snd_hw_free(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = substream->private_data;
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = asoc_rtd_to_cpu(rtd, 0);
	struct sdw_stream_runtime *sruntime = data->sruntime[cpu_dai->id];

	return qcom_snd_sdw_hw_free(substream, sruntime,
				    &data->stream_prepared[cpu_dai->id]);
}

static const struct snd_soc_ops sm8250_be_ops = {
	.startup = sm8250_snd_startup,
	.hw_params = sm8250_snd_hw_params,
	.hw_free = sm8250_snd_hw_free,
	.prepare = sm8250_snd_prepare,
};

static void sm8250_add_be_ops(struct snd_soc_card *card)
{
	struct snd_soc_dai_link *link;
	int i;

	for_each_card_prelinks(card, i, link) {
		if (link->no_pcm == 1) {
			link->init = sm8250_snd_init;
			link->be_hw_params_fixup = sm8250_be_hw_params_fixup;
			link->ops = &sm8250_be_ops;
		}
	}
}

static int sm8250_platform_probe(struct platform_device *pdev)
{
	struct snd_soc_card *card;
	struct sm8250_snd_data *data;
	struct device *dev = &pdev->dev;
	int ret;

	card = devm_kzalloc(dev, sizeof(*card), GFP_KERNEL);
	if (!card)
		return -ENOMEM;

	card->owner = THIS_MODULE;
	/* Allocate the private data */
	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	card->dev = dev;
	dev_set_drvdata(dev, card);
	snd_soc_card_set_drvdata(card, data);
	ret = qcom_snd_parse_of(card);
	if (ret)
		return ret;

	card->driver_name = DRIVER_NAME;
	sm8250_add_be_ops(card);
	return devm_snd_soc_register_card(dev, card);
}

static const struct of_device_id snd_sm8250_dt_match[] = {
	{.compatible = "qcom,sm8250-sndcard"},
	{.compatible = "qcom,qrb4210-rb2-sndcard"},
	{.compatible = "qcom,qrb5165-rb5-sndcard"},
	{}
};

MODULE_DEVICE_TABLE(of, snd_sm8250_dt_match);

static struct platform_driver snd_sm8250_driver = {
	.probe  = sm8250_platform_probe,
	.driver = {
		.name = "snd-sm8250",
		.of_match_table = snd_sm8250_dt_match,
	},
};
module_platform_driver(snd_sm8250_driver);
MODULE_AUTHOR("Srinivas Kandagatla <srinivas.kandagatla@linaro.org");
MODULE_DESCRIPTION("SM8250 ASoC Machine Driver");
MODULE_LICENSE("GPL v2");
