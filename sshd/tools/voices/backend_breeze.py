"""Breeze TTS 2 in this process, the way its own infer.py does one request (load_runtime, FastBreezeStreamingRuntime in eager mode, prepare_inputs,
iter_audio_chunks), with the model loaded once for all clips. Design: the description as the instruction. Direction: the same, plus a reference clip
and its words (the "ref_edit" template), which keeps the voice. cfg 4 for both, as its README advises for instructions.

The weights (BreezeBlue/Breeze-TTS-2, revision 3e28c5151381a722f1d8661b4118c298caa77aa4) and what they make are for research and non-commercial use
only. No voice here imitates a real person. Runs in WSL."""
import json, os, sys

from ttslib import Stop

CFG = 4.0
# name -> bytes (the files that take long to arrive)
FILES = {'model-00001-of-00002.safetensors': 4961989890, 'model-00002-of-00002.safetensors': 2004567152,
         'audio_tokenizer/model.safetensors': 682293092, 'tokenizer.json': 33386945}


class Breeze:
    name, need_mib = 'breeze', 8704

    def __init__(self, model_dir, repo, gate_check=lambda: None):
        if not repo or not os.path.isfile(os.path.join(repo, 'infer.py')):
            raise Stop('--repo must be the breeze-tts source folder (with infer.py)')
        self.model_dir, self.repo, self.gate_check, self.runtime = os.path.abspath(model_dir), os.path.abspath(repo), gate_check, None

    def missing(self):
        for name, size in FILES.items():
            p = os.path.join(self.model_dir, name)
            if not os.path.isfile(p) or os.path.getsize(p) != size:
                return '%s is not there in full yet' % name
        try:
            import numpy, qwen_tts, soundfile, torch, transformers  # noqa: F401
        except Exception as e:  # (a half-installed package can fail in other ways)
            return 'the venv is not complete yet (%s)' % e
        return ''

    def load(self):
        sys.path.insert(0, self.repo)
        from pathlib import Path

        import torch
        from breeze_infer.runtime import load_runtime, resolve_device, update_generation_config_for_breeze
        from models.fast_streaming import FastBreezeStreamingRuntime, FastStreamingConfig
        if not torch.cuda.is_available():
            raise Stop('no CUDA device')
        self.torch = torch
        tokenizer, model, audio_tokenizer = load_runtime(Path(self.model_dir), device=resolve_device(), attn_implementation='eager')
        update_generation_config_for_breeze(model)
        config = FastStreamingConfig(max_new_tokens=1500, max_seq_len=2048, fast_all=None, fast_text_encoder=False, fast_backbone_prefill=False,
                                     fast_backbone_decode=False, fast_depth_decoder=False, fast_codec=False, repetition_penalty=1.1)
        self.runtime = FastBreezeStreamingRuntime(model, audio_tokenizer, config, tokenizer=tokenizer)
        self.parts = tokenizer, model, audio_tokenizer

    def close(self):
        self.runtime = None

    def peak_vram_mib(self):
        peak = self.torch.cuda.max_memory_reserved() // 1048576
        self.torch.cuda.reset_peak_memory_stats()
        return peak

    def _run(self, request, seed, out):
        import soundfile as sf
        from breeze_infer.runtime import set_all_seeds
        from breeze_infer.templates import get_template, prepare_inputs, select_template_name
        tokenizer, model, audio_tokenizer = self.parts
        set_all_seeds(seed)
        inputs = prepare_inputs(tokenizer, audio_tokenizer, model, [request], get_template(select_template_name(request)),
                                guidance_scale=CFG, guidance_scale_ref=None, guidance_scale_ins=None)
        part = out + '.part'
        with sf.SoundFile(part, mode='w', samplerate=self.runtime.sample_rate, channels=1, subtype='PCM_16', format='WAV') as f:
            for i, chunk in enumerate(self.runtime.iter_audio_chunks(inputs, request_id=request['id'], seed=seed)):
                f.write(chunk.audio)
                if i % 8 == 7:
                    self.gate_check()
        os.replace(part, out)

    def design(self, description, text, seed, out):
        self._run({'id': 'design', 'text': text, 'speaker': 'S0', 'instruction': description}, seed, out)

    def speak(self, ref_wav, ref_text, direction, text, seed, out):
        self._run({'id': 'direct', 'text': text, 'speaker': 'S0', 'instruction': direction, 'ref_audio_path': ref_wav, 'ref_text': ref_text}, seed, out)
