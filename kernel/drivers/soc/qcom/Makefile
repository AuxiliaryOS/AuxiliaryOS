target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/cmd-db.c.o
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/firmware.c.o
include $(TOPDIR)/kernel/drivers/soc/qcom/boot-memory/Makefile
target-kernel-drivers-soc-qcom += $(target-kernel-drivers-soc-qcom-boot-memory)
include $(TOPDIR)/kernel/drivers/soc/qcom/crm/Makefile
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/pmic-i2c.c.o
include $(TOPDIR)/kernel/drivers/soc/qcom/rpmh-rsc/Makefile
target-kernel-drivers-soc-qcom += $(target-kernel-drivers-soc-qcom-rpmh-rsc)
include $(TOPDIR)/kernel/drivers/soc/qcom/smd-rpm/Makefile
target-kernel-drivers-soc-qcom += $(target-kernel-drivers-soc-qcom-smd-rpm)
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/geni-se.c.o
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/geni-se-wrapper.c.o
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/qup.c.o
include $(TOPDIR)/kernel/drivers/soc/qcom/ice/Makefile
target-kernel-drivers-soc-qcom += $(target-kernel-drivers-soc-qcom-ice)
include $(TOPDIR)/kernel/drivers/soc/qcom/llcc/Makefile
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/llcc/builtin.a
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/mdt-loader.c.o
include $(TOPDIR)/kernel/drivers/soc/qcom/qcom-aoss-soc/Makefile
target-kernel-drivers-soc-qcom += $(target-kernel-drivers-soc-qcom-qcom-aoss-soc)
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/qcom-pil-info.c.o
include $(TOPDIR)/kernel/drivers/soc/qcom/qcom-stats/Makefile
target-kernel-drivers-soc-qcom += $(target-kernel-drivers-soc-qcom-qcom-stats)
include $(TOPDIR)/kernel/drivers/soc/qcom/spm/Makefile
target-kernel-drivers-soc-qcom += $(target-kernel-drivers-soc-qcom-spm)
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/pd-mapper.c.o
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/rmtfs-mem.c.o
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/rmtfs-ipcbus.c.o
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/rmtfs-service.c.o
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/tqftp.c.o
include $(TOPDIR)/kernel/drivers/soc/qcom/smem/Makefile
target-kernel-drivers-soc-qcom += $(target-kernel-drivers-soc-qcom-smem)
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/smem-state.c.o
include $(TOPDIR)/kernel/drivers/soc/qcom/smsm/Makefile
target-kernel-drivers-soc-qcom += $(target-kernel-drivers-soc-qcom-smsm)
include $(TOPDIR)/kernel/drivers/soc/qcom/smp2p/Makefile
target-kernel-drivers-soc-qcom += $(target-kernel-drivers-soc-qcom-smp2p)
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/pmic-glink.c.o
include $(TOPDIR)/kernel/drivers/soc/qcom/pmic-glink-altmode/Makefile
target-kernel-drivers-soc-qcom += $(target-kernel-drivers-soc-qcom-pmic-glink-altmode)
include $(TOPDIR)/kernel/drivers/soc/qcom/pmic-glink-ucsi/Makefile
target-kernel-drivers-soc-qcom += $(target-kernel-drivers-soc-qcom-pmic-glink-ucsi)
target-kernel-drivers-soc-qcom += $(O)/kernel/drivers/soc/qcom/battery-embedded.S.o

battery-description-dtbs := $(patsubst $(TOPDIR)/%.dts,$(O)/%.dtb,$(sort $(wildcard $(TOPDIR)/data/battery/*.dts)))

$(O)/data/battery/embedded.bin: $(battery-description-dtbs) $(TOPDIR)/kernel/drivers/soc/qcom/Makefile
	@mkdir -p $(@D)
	@echo "  PACK    $$(realpath --relative-to=$(O) $@)"
	@set -e; : > $@.tmp; for dtb in $(battery-description-dtbs);do \
		cat $$dtb >> $@.tmp; n=$$(stat -c %s $$dtb); \
		dd if=/dev/zero bs=1 count=$$(((8-n%8)%8)) status=none >> $@.tmp; \
	done; mv $@.tmp $@

$(O)/data/battery/%.dtb: data/battery/%.dts
	@mkdir -p $(@D)
	@echo "  DTC     $$(realpath --relative-to=$(O) $@)"
	@$(CPP) -x assembler-with-cpp -I$(TOPDIR)/include $< -o $@.tmp
	@dtc -I dts -O dtb -o $@ $@.tmp

$(O)/kernel/drivers/soc/qcom/battery-embedded.S.o: $(O)/data/battery/embedded.bin
$(O)/kernel/drivers/soc/qcom/battery-embedded.S.o: target-flags-kernel-drivers-soc-qcom += -DOUTDIR=$(O)
