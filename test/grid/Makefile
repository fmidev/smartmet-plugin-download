include $(shell echo $${PREFIX-/usr})/share/smartmet/devel/makefile.inc

TEST_TIMEOUT ?= 900

# Additional grid test data from the smartmet-qdtools-test-data package; a latlon
# grid scanned from north to south, for testing that the data is not vertically
# flipped when fetching data using the original geometry

QDTOOLS_GRIB := $(datadir)/smartmet/test/data/qdtools/input/grib/LC-0TO1_ground_0_ll_3600_1801_0_000.grib

# A global thunderstorm probability grid scanned from north to south, for testing the
# fast native data fetching (direct copy) of a global grid. Reuses geometry 5204.

ECGMTA_GRIB := $(datadir)/smartmet/test/data/grib/ecgmta/ecgmta_pot_prcnt.grib

# Small rotated latlon, polar stereographic and Lambert conformal grids scanned from north
# to south (extra/north_to_south), for testing that the grid is placed from the right corner

NORTH_TO_SOUTH_DIR := $(CURDIR)/extra/north_to_south

# Small polar stereographic grids with a pole in the middle of the grid and across the
# antimeridian (extra/polar), for testing the areas of such grids

POLAR_DIR := $(CURDIR)/extra/polar

# Starts the Redis test database listening only on a Unix socket below /tmp
GRID_TEST_REDIS ?= smartmet-grid-test-redis

all:

test test-grid:	start-redis-db
	if $(MAKE) test-impl; then ok=true; else ok=false; fi; $(MAKE) stop-redis-db; $$ok

clean:
	rm -rf failures
	-$(GRID_TEST_REDIS) stop
	rm -rf cnf/grid

test-impl:
	mkdir -p tmp
	@echo ""
	@echo "*******************************************************************"
	@echo "*** Testing legacy /download interface, grid-engine source      ***"
	@echo "*** (requests: test/grid/input, failures: test/grid/failures)   ***"
	@echo "*** NOTE: test names are the same as in the querydata and       ***"
	@echo "*** coverages suites; these are separate grid-source tests      ***"
	@echo "*******************************************************************"
	@echo ""
	@ok=true; \
	$(TEST_RUNNER) smartmet-plugin-test \
		--handler /download \
		--reactor-config cnf/reactor.conf \
		--timeout $(TEST_TIMEOUT) || ok=false; \
	echo ""; \
	echo "*** OGC API Coverages metadata of grid-engine producers         ***"; \
	echo "*** (requests: test/grid/input-coverages)                       ***"; \
	echo ""; \
	$(TEST_RUNNER) smartmet-plugin-test \
		--handler /coverages \
		--reactor-config cnf/reactor.conf \
		--input-dir input-coverages \
		--num-threads 4 \
		--timeout $(TEST_TIMEOUT) || ok=false; \
	$$ok

start-redis-db:
	$(GRID_TEST_REDIS) start
	$(MAKE) register-qdtools-data
	$(MAKE) register-ecgmta-data
	$(MAKE) register-north-to-south-data
	$(MAKE) register-polar-data

# Newer smartmet-qdtools-test-data packages ship the grib xz compressed. The grid
# engine cannot read compressed files, so serve the test data from a local directory
# which links to the installed data and holds an uncompressed copy of the grib.

LOCAL_DATA_DIR := $(CURDIR)/tmp/data

register-qdtools-data:
	@test -s $(QDTOOLS_GRIB) || test -s $(QDTOOLS_GRIB).xz || { \
	    echo "$(QDTOOLS_GRIB) not found; install smartmet-qdtools-test-data"; false; }
	rm -rf $(LOCAL_DATA_DIR)
	mkdir -p $(LOCAL_DATA_DIR)/qdtools/input/grib
	for f in $(datadir)/smartmet/test/data/*; do \
	    test "$$(basename $$f)" = qdtools || ln -s $$f $(LOCAL_DATA_DIR)/; \
	done
	if test -s $(QDTOOLS_GRIB); then \
	    ln -s $(QDTOOLS_GRIB) $(LOCAL_DATA_DIR)/qdtools/input/grib/; \
	else \
	    xz -dc $(QDTOOLS_GRIB).xz > $(LOCAL_DATA_DIR)/qdtools/input/grib/$(notdir $(QDTOOLS_GRIB)); \
	fi
	sed -i 's|directory = "$(datadir)/smartmet/test/data"|directory = "$(LOCAL_DATA_DIR)"|' cnf/grid/engine/grid-engine.conf
	@echo "*** Registering qdtools test data into the Redis database."
	cat extra/fmi_geometries_qdtools.csv >> cnf/grid/library/test/fmi_geometries.csv
	echo "qdtools_ll:5204" >> cnf/grid/engine/producers_test.csv
	echo "qdtools_ll;LC-0TO1;2;LC-0TO1;5204;1;1;00000;1;1;1;0;E;;;;" >> cnf/grid/engine/mapping_fmi_test.csv
	@$(GRID_TEST_REDIS) cli zadd test.producers 0 "12;qdtools_ll;qdtools_ll;;0;0" > /dev/null
	@$(GRID_TEST_REDIS) cli zadd test.generations 0 "13;0;12;qdtools_ll:20190606T180000;;20190606T180000;1;0;0" > /dev/null
	@$(GRID_TEST_REDIS) cli zadd test.files 0 "20;2;/qdtools/input/grib/LC-0TO1_ground_0_ll_3600_1801_0_000.grib;12;13;0;1;0;;" > /dev/null
	@$(GRID_TEST_REDIS) cli zadd test.content 0 "20;0;2;0;6483708;12;13;0;20190606T180000;143;LC-0TO1;0;0;0;0;0;1;1;1;0;0to1;;1;-1;0;0;0;5204;;" > /dev/null
	@$(GRID_TEST_REDIS) cli set test.producerCounter 12 > /dev/null
	@$(GRID_TEST_REDIS) cli set test.generationCounter 13 > /dev/null
	@$(GRID_TEST_REDIS) cli set test.fileCounter 20 > /dev/null

# Register the global thunderstorm probability grid (reuses geometry 5204).
register-ecgmta-data:
	@test -s $(ECGMTA_GRIB) || { \
	    echo "$(ECGMTA_GRIB) not found; update smartmet-test-data"; false; }
	@echo "*** Registering ecgmta test data into the Redis database."
	echo "ecgmta:5204" >> cnf/grid/engine/producers_test.csv
	echo "ecgmta;POT-PRCNT;2;POT-PRCNT;5204;1;1;00000;1;1;1;0;E;;;;" >> cnf/grid/engine/mapping_fmi_test.csv
	@$(GRID_TEST_REDIS) cli zadd test.producers 0 "13;ecgmta;ecgmta;;0;0" > /dev/null
	@$(GRID_TEST_REDIS) cli zadd test.generations 0 "14;0;13;ecgmta:20260615T120000;;20260615T120000;1;0;0" > /dev/null
	@$(GRID_TEST_REDIS) cli zadd test.files 0 "21;2;/grib/ecgmta/ecgmta_pot_prcnt.grib;13;14;0;1;0;;" > /dev/null
	@$(GRID_TEST_REDIS) cli zadd test.content 0 "21;0;2;0;5673333;13;14;0;20260616T000000;701;POT-PRCNT;0;0;0;0;0;1;1;1;0;%;;1;-1;0;0;0;5204;;" > /dev/null
	@$(GRID_TEST_REDIS) cli set test.producerCounter 13 > /dev/null
	@$(GRID_TEST_REDIS) cli set test.generationCounter 14 > /dev/null
	@$(GRID_TEST_REDIS) cli set test.fileCounter 21 > /dev/null

# Register the grids scanned from north to south. The value of a grid point is
# 100 * latitude + longitude of the point.
register-north-to-south-data:
	@echo "*** Registering the grids scanned from north to south into the Redis database."
	ln -s $(NORTH_TO_SOUTH_DIR) $(LOCAL_DATA_DIR)/north_to_south
	cat extra/fmi_geometries_north_to_south.csv >> cnf/grid/library/test/fmi_geometries.csv
	@id=14; \
	for grid in rll:5205 pst:5930 lcc:6010; do \
	    name=ns_$${grid%:*}; \
	    geom=$${grid#*:}; \
	    file=north_to_south/$${grid%:*}_ns.grib; \
	    size=$$(stat -c %s $(LOCAL_DATA_DIR)/$$file); \
	    echo "$$name:$$geom" >> cnf/grid/engine/producers_test.csv; \
	    echo "$$name;T-K;2;T-K;$$geom;1;0;00000;1;1;1;0;E;;;1;" >> cnf/grid/engine/mapping_fmi_test.csv; \
	    $(GRID_TEST_REDIS) cli zadd test.producers 0 "$$id;$$name;$$name;;0;0" > /dev/null; \
	    $(GRID_TEST_REDIS) cli zadd test.generations 0 "$$((id+1));0;$$id;$$name:20260101T120000;;20260101T120000;1;0;0" > /dev/null; \
	    $(GRID_TEST_REDIS) cli zadd test.files 0 "$$((id+8));2;/$$file;$$id;$$((id+1));0;1;0;;" > /dev/null; \
	    $(GRID_TEST_REDIS) cli zadd test.content 0 "$$((id+8));0;2;0;$$size;$$id;$$((id+1));0;20260101T180000;153;T-K;1000000004;VAR_192-0-4;VAR_192-0-4;4;Temperature;0;0;0;0;K;;0;-1;0;0;0;$$geom;;" > /dev/null; \
	    id=$$((id+1)); \
	done
	@$(GRID_TEST_REDIS) cli set test.producerCounter 16 > /dev/null
	@$(GRID_TEST_REDIS) cli set test.generationCounter 17 > /dev/null
	@$(GRID_TEST_REDIS) cli set test.fileCounter 24 > /dev/null

# Register the polar stereographic grids around the poles and across the antimeridian. The
# value of a grid point is 100 * latitude + longitude of the point.
register-polar-data:
	@echo "*** Registering the grids around the poles and across the antimeridian into the Redis database."
	ln -s $(POLAR_DIR) $(LOCAL_DATA_DIR)/polar
	cat extra/fmi_geometries_polar.csv >> cnf/grid/library/test/fmi_geometries.csv
	@id=17; \
	for grid in north_pole:5931 south_pole:5932 antimeridian:5933; do \
	    name=$${grid%:*}; \
	    geom=$${grid#*:}; \
	    file=polar/$$name.grib; \
	    size=$$(stat -c %s $(LOCAL_DATA_DIR)/$$file); \
	    echo "$$name:$$geom" >> cnf/grid/engine/producers_test.csv; \
	    echo "$$name;T-K;2;T-K;$$geom;1;0;00000;1;1;1;0;E;;;1;" >> cnf/grid/engine/mapping_fmi_test.csv; \
	    $(GRID_TEST_REDIS) cli zadd test.producers 0 "$$id;$$name;$$name;;0;0" > /dev/null; \
	    $(GRID_TEST_REDIS) cli zadd test.generations 0 "$$((id+1));0;$$id;$$name:20260101T120000;;20260101T120000;1;0;0" > /dev/null; \
	    $(GRID_TEST_REDIS) cli zadd test.files 0 "$$((id+8));2;/$$file;$$id;$$((id+1));0;1;0;;" > /dev/null; \
	    $(GRID_TEST_REDIS) cli zadd test.content 0 "$$((id+8));0;2;0;$$size;$$id;$$((id+1));0;20260101T180000;153;T-K;1000000004;VAR_192-0-4;VAR_192-0-4;4;Temperature;0;0;0;0;K;;0;-1;0;0;0;$$geom;;" > /dev/null; \
	    id=$$((id+1)); \
	done
	@$(GRID_TEST_REDIS) cli set test.producerCounter 19 > /dev/null
	@$(GRID_TEST_REDIS) cli set test.generationCounter 20 > /dev/null
	@$(GRID_TEST_REDIS) cli set test.fileCounter 27 > /dev/null

stop-redis-db:
	$(GRID_TEST_REDIS) stop
