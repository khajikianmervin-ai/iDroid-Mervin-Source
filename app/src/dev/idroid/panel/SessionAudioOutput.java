// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

/** In-memory selection scoped to a guest boot, never an Android-wide route. */
final class SessionAudioOutput {
    private int boot;
    private Selection current = new Selection();

    synchronized Selection forBoot(int generation) {
        if (generation != boot) {
            boot = generation;
            current = new Selection();
        }
        return current;
    }

    synchronized void removed(int id) {
        current.clearIf(id);
    }

    static final class Selection {
        static final int DEFAULT = -1;
        private int id = DEFAULT;
        private boolean automatic = true;

        synchronized int get() { return id; }
        synchronized boolean isAutomatic() { return automatic; }
        synchronized void set(int output) {
            id = output;
            automatic = false;
        }
        synchronized void clearIf(int output) {
            if (id == output && output != DEFAULT) {
                id = DEFAULT;
                automatic = true;
            }
        }
    }
}
