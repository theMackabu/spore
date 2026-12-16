mod compiler;

use super::{
    cpu::Cpu,
    memory::{Memory, Translation, Watch, code_writes},
};
use std::cell::Cell;

#[link(wasm_import_module = "spore")]
unsafe extern "C" {
    fn jit_compile(slot: usize, slots: usize, module: *const u8, size: usize) -> usize;
}

type Compiled = unsafe extern "C" fn(*mut Cpu, u32, *const Translation, u32) -> u32;

macro_rules! counter {
    ($cell:ident, $name:ident) => {
        thread_local! { static $cell: Cell<u64> = const { Cell::new(0) }; }
        #[unsafe(no_mangle)]
        pub extern "C" fn $name() -> u64 {
            $cell.get()
        }
    };
}
counter!(INSTRUCTIONS, compiled_instructions);
counter!(LOOKUPS, jit_lookups);
counter!(CHECKS, jit_revalidations);
counter!(BYTES, jit_checked_bytes);
counter!(MAPPINGS, mapping_changes);
counter!(SYSCALLS, syscall_count);
counter!(EVICTIONS, jit_evictions);

pub fn mapping_change() {
    MAPPINGS.set(MAPPINGS.get() + 1);
}
pub fn syscall() {
    SYSCALLS.set(SYSCALLS.get() + 1);
}

struct Span {
    pc: u64,
    words: Vec<u32>,
    watch: Watch,
}

struct Entry {
    pc: u64,
    hits: u32,
    function: Compiled,
    mapping: (usize, u64),
    writes: u64,
    code: Vec<Span>,
    count: u32,
}

impl Entry {
    #[inline]
    fn current(&mut self, memory: &Memory) -> bool {
        if self.mapping != memory.mapping() {
            return false;
        }
        if self.writes != code_writes() {
            if !self.code.iter().all(|span| span.watch.current()) {
                return false;
            }
            self.writes = code_writes();
        }
        true
    }

    fn validate(&mut self, memory: &mut Memory) -> bool {
        if self.current(memory) {
            return true;
        }
        CHECKS.set(CHECKS.get() + 1);
        // Check every span, including targets reached through predicted branches.
        // A partial match must never certify the entry for either address space.
        let mut changed = Vec::new();
        for (index, span) in self.code.iter().enumerate() {
            let Some(words) = memory.trace_words(span.pc) else {
                return false;
            };
            if !span.watch.matches(words) {
                BYTES.set(BYTES.get() + span.words.len() as u64 * 4);
                if !words.starts_with(&span.words) {
                    return false;
                }
                changed.push((index, Watch::new(words)));
            }
        }
        for (index, watch) in changed {
            self.code[index].watch = watch;
        }
        self.writes = code_writes();
        self.mapping = memory.mapping();
        true
    }
}

const SETS: usize = 1024;
const WAYS: usize = 4;
const THRESHOLD: u16 = 256;

#[derive(Clone, Copy, Default)]
struct Candidate {
    pc: u64,
    visits: u16,
    unsupported: Option<u32>,
}

pub struct Cache {
    entries: Vec<Option<Entry>>,
    dispatch: Vec<usize>,
    candidates: Vec<[Candidate; 2]>,
}

impl Cache {
    pub fn new() -> Self {
        Self {
            entries: (0..SETS * WAYS).map(|_| None).collect(),
            dispatch: (0..SETS).map(|set| set * WAYS).collect(),
            candidates: vec![[Candidate::default(); 2]; SETS * 2],
        }
    }

    #[inline(always)]
    pub fn run(&mut self, cpu: &mut Cpu, budget: u32) -> u32 {
        let pc = cpu.f.pc;
        if pc & 3 != 0 || cpu.reservation.is_some() {
            return 0;
        }
        let set = ((pc >> 2) ^ (pc >> 12) ^ (pc >> 22)) as usize & (SETS - 1);
        let index = self.dispatch[set];
        let entry = if let Some(entry) = &mut self.entries[index]
            && entry.pc == pc
            && entry.current(&cpu.memory)
        {
            entry
        } else {
            let Some(index) = self.lookup(cpu, pc, set) else {
                return 0;
            };
            self.dispatch[set] = index;
            self.entries[index].as_mut().unwrap()
        };
        if entry.count > budget {
            return 0;
        }
        entry.hits = entry.hits.saturating_add(1);
        let result = unsafe { (entry.function)(cpu, budget, cpu.memory.table(), 0) };
        let retired = result & i32::MAX as u32;
        if result != retired {
            cpu.syscall();
        }
        INSTRUCTIONS.set(INSTRUCTIONS.get() + u64::from(retired));
        retired
    }

    // Admission uses an independent hash so a fifth colliding PC cannot
    // displace all four traces before any of them have warmed up.
    fn candidate(&mut self, pc: u64) -> &mut Candidate {
        let hash = (pc >> 2).wrapping_mul(0x9e3779b97f4a7c15);
        let index = hash >> (64 - self.candidates.len().ilog2());
        let pair = &mut self.candidates[index as usize];
        if pair[0].pc != pc {
            pair.swap(0, 1);
            if pair[0].pc != pc {
                pair[0] = Candidate {
                    pc,
                    ..Default::default()
                };
            }
        }
        &mut pair[0]
    }

    #[cold]
    fn lookup(&mut self, cpu: &mut Cpu, pc: u64, set: usize) -> Option<usize> {
        LOOKUPS.set(LOOKUPS.get() + 1);
        let base = set * WAYS;
        for index in base..base + WAYS {
            if let Some(entry) = &mut self.entries[index]
                && entry.pc == pc
                && entry.validate(&mut cpu.memory)
            {
                cpu.memory.sync_writes();
                return Some(index);
            }
        }
        let candidate = self.candidate(pc);
        if candidate.visits < THRESHOLD {
            candidate.visits += 1;
            return None;
        }
        let first = cpu.memory.trace_words(pc)?[0];
        if candidate.unsupported == Some(first) {
            return None;
        }
        let Some(trace) = compiler::compile(pc, &mut cpu.memory, &cpu.branches) else {
            candidate.unsupported = Some(first);
            return None;
        };
        *candidate = Candidate::default();
        let ways = &mut self.entries[base..base + WAYS];
        let way = ways.iter().position(Option::is_none).unwrap_or_else(|| {
            // Decay on replacement so an old workload cannot pin the set.
            for entry in ways.iter_mut().flatten() {
                entry.hits >>= 1;
            }
            ways.iter()
                .enumerate()
                .min_by_key(|(_, e)| e.as_ref().unwrap().hits)
                .unwrap()
                .0
        });
        let index = base + way;
        let address = unsafe {
            jit_compile(
                index,
                self.entries.len(),
                trace.module.as_ptr(),
                trace.module.len(),
            )
        };
        // An emitter failure is retryable after another warm-up. Keep the old
        // module and its dependencies until the new module actually exists.
        if address == 0 {
            return None;
        }
        let code = trace
            .spans
            .into_iter()
            .map(|(pc, words)| {
                let watch = Watch::new(cpu.memory.trace_words(pc).unwrap());
                Span { pc, words, watch }
            })
            .collect();
        cpu.memory.sync_writes();
        if self.entries[index].is_some() {
            EVICTIONS.set(EVICTIONS.get() + 1);
        }
        self.entries[index] = Some(Entry {
            pc,
            hits: 0,
            code,
            count: trace.count,
            mapping: cpu.memory.mapping(),
            writes: code_writes(),
            function: unsafe { std::mem::transmute::<usize, Compiled>(address) },
        });
        Some(index)
    }
}
