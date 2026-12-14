QCC ?= qcc

.PHONY: all clean

all: latency_experiment

latency_experiment: latency_experiment.c
	$(QCC) -Vgcc_ntox86_64 -Wall -Wextra -O2 -o $@ $<

clean:
	rm -f latency_experiment
