"""Breeze TTS 2 for many clips at once: one eager, batched `generate` per batch, as `_generate_batch_pcm` of its breeze_infer/api.py does it (the
streaming runtime takes one request at a time, so it is not built here and the checkpoint's weights stay as loaded). The clips of a batch may have
their own instruction; a batch is kept to one voice and similar lengths so little is padding. Written against the source; not yet run on a GPU."""
import sys

import numpy as np

from backend_breeze import CFG, Breeze
from ttslib import Stop

FRAMES_PER_SECOND = 12.5   # of the audio tokenizer; only used to cap a runaway line


class BreezeBatch(Breeze):
    hook = staticmethod(lambda: None)   # raises to leave a batch in the middle

    def __init__(self, model_dir, repo, batch):
        super().__init__(model_dir, repo)
        self.max_batch = batch

    def load(self):
        sys.path.insert(0, self.repo)
        from pathlib import Path

        import torch
        from breeze_infer.batch import BatchDepthDecoder
        from breeze_infer.runtime import load_runtime, resolve_device, update_generation_config_for_breeze
        if not torch.cuda.is_available():
            raise Stop('no CUDA device')
        self.torch = torch
        free, total = torch.cuda.mem_get_info()
        # Past the card's memory Windows would page it instead of failing, at a crawl; with this it raises and the batch is halved
        torch.cuda.set_per_process_memory_fraction(min(1.0, max(0.1, (free - (500 << 20)) / total)))
        self.parts = load_runtime(Path(self.model_dir), device=resolve_device(), attn_implementation='eager')
        update_generation_config_for_breeze(self.parts[1])
        self.depth = BatchDepthDecoder(self.parts[1], max_batch_size=self.max_batch)
        self.rate = int(self.parts[1].config.codec_config.sampling_rate)

    def close(self):
        self.parts = self.depth = None

    torch = None   # until load()

    def reserved_mib(self):
        return self.torch.cuda.memory_reserved() // 1048576 if self.torch else 0

    def empty_cache(self):
        self.torch.cuda.empty_cache()

    def batch(self, items, seed):
        """items: dicts with text, instruction and ref_wav + ref_text (all of them, or none: voice design) -> [(samples, rate)]"""
        torch = self.torch
        from breeze_infer.batch import eager_batch_modules
        from breeze_infer.runtime import set_all_seeds
        from breeze_infer.templates import get_template, prepare_inputs, select_template_name
        from models.logits_process import GeneratedTokenRepetitionPenaltyLogitsProcessor
        from transformers.generation.logits_process import LogitsProcessor, LogitsProcessorList

        hook = self.hook

        class Watch(LogitsProcessor):
            frames = 0

            def __call__(self, input_ids, scores):
                self.frames += 1
                if self.frames % 8 == 0:
                    hook()
                return scores

        tokenizer, model, audio_tokenizer = self.parts
        requests = []
        for i, item in enumerate(items):
            r = {'id': 'batch-%d' % i, 'text': item['text'], 'speaker': 'S0', 'instruction': item['instruction']}
            if item.get('ref_wav'):
                r['ref_audio_path'], r['ref_text'] = item['ref_wav'], item['ref_text']
            requests.append(r)
        longest = max(len(x['text'].split()) for x in items)
        max_new = min(1500, int((longest / 1.2 + 6) * FRAMES_PER_SECOND))
        set_all_seeds(seed)
        inputs = prepare_inputs(tokenizer, audio_tokenizer, model, requests, get_template(select_template_name(requests[0])),
                                guidance_scale=CFG, guidance_scale_ref=None, guidance_scale_ins=None)
        processors = LogitsProcessorList([GeneratedTokenRepetitionPenaltyLogitsProcessor(1.1), Watch()])
        with eager_batch_modules(model):
            self.depth.prepare(len(items))
            set_all_seeds(seed)   # (the capture uses random numbers)
            with torch.inference_mode(), self.depth.bound(model):
                audio = model.generate(**inputs, output_audio=True, audio_tokenizer=audio_tokenizer, logits_processor=processors, max_new_tokens=max_new)
        if len(audio) != len(items):
            raise RuntimeError('%d clips for %d lines' % (len(audio), len(items)))
        return [(a.detach().float().cpu().numpy().reshape(-1), self.rate) for a in audio]
