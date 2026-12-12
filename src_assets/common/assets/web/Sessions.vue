<template>
  <Navbar></Navbar>
  <div id="content" class="container">
    <div class="d-flex align-items-center justify-content-between gap-3 flex-wrap my-4">
      <h1 class="mb-0">{{ $t('sessions.title') }}</h1>
      <div class="d-flex align-items-center gap-3">
        <div class="form-check form-switch mb-0">
          <input class="form-check-input" type="checkbox" id="sessions-auto-refresh" v-model="autoRefresh" @change="toggleAutoRefresh">
          <label class="form-check-label" for="sessions-auto-refresh">{{ $t('sessions.auto_refresh') }}</label>
        </div>
        <button class="btn btn-outline-secondary" type="button" @click="fetchSessions">
          <refresh-cw :size="17" class="icon"></refresh-cw>
          {{ $t('sessions.refresh') }}
        </button>
      </div>
    </div>

    <div class="alert alert-success" v-if="successMessage">{{ successMessage }}</div>
    <div class="alert alert-danger" v-if="errorMessage">{{ errorMessage }}</div>

    <div class="card">
      <div class="card-body">
        <p class="mb-0" v-if="!sessions.length">{{ $t('sessions.no_sessions') }}</p>
        <table class="table mb-0" v-else>
          <thead>
            <tr>
              <th scope="col">{{ $t('sessions.client') }}</th>
              <th scope="col">{{ $t('sessions.ip_address') }}</th>
              <th scope="col">{{ $t('sessions.duration') }}</th>
              <th scope="col">{{ $t('sessions.actions') }}</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="session in sessions" :key="session.id">
              <td>{{ session.client_name }}</td>
              <td>{{ session.ip_address }}</td>
              <td>{{ formatDuration(session.duration_seconds) }}</td>
              <td>
                <button class="btn btn-sm btn-danger" type="button" :disabled="disconnecting" @click="disconnectSession(session)">
                  {{ $t('sessions.disconnect') }}
                </button>
              </td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>
  </div>
</template>

<script>
  import Navbar from './Navbar.vue'
  import { apiFetch } from './fetch_utils'
  import { RefreshCw } from '@lucide/vue'

  export default {
    components: {
      Navbar,
      RefreshCw,
    },
    data() {
      return {
        sessions: [],
        autoRefresh: true,
        refreshTimer: null,
        disconnecting: false,
        successMessage: null,
        errorMessage: null,
      }
    },
    async created() {
      await this.fetchSessions()
      this.toggleAutoRefresh()
    },
    beforeUnmount() {
      clearInterval(this.refreshTimer)
    },
    methods: {
      async fetchSessions() {
        try {
          const response = await fetch('./api/sessions')
          const data = await response.json()
          this.sessions = data.status ? data.sessions || [] : []
        } catch (e) {
          console.error('Error fetching sessions:', e)
        }
      },
      toggleAutoRefresh() {
        clearInterval(this.refreshTimer)
        this.refreshTimer = this.autoRefresh ? setInterval(() => this.fetchSessions(), 5000) : null
      },
      formatDuration(seconds) {
        if (seconds < 60) {
          return `${seconds}s`
        }
        if (seconds < 3600) {
          return `${Math.floor(seconds / 60)}m ${seconds % 60}s`
        }
        return `${Math.floor(seconds / 3600)}h ${Math.floor((seconds % 3600) / 60)}m`
      },
      async disconnectSession(session) {
        if (!globalThis.confirm(`${this.$t('sessions.confirm_disconnect')} ${session.client_name}?`)) {
          return
        }
        this.disconnecting = true
        this.successMessage = null
        this.errorMessage = null
        try {
          const response = await apiFetch('./api/sessions/disconnect', {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ session_id: session.id }),
          })
          const data = await response.json()
          if (data.status) {
            this.successMessage = this.$t('sessions.disconnected')
          } else {
            this.errorMessage = this.$t('sessions.disconnect_error')
          }
        } catch (e) {
          console.error('Error disconnecting session:', e)
          this.errorMessage = this.$t('sessions.disconnect_error')
        }
        this.disconnecting = false
        await this.fetchSessions()
        setTimeout(() => {
          this.successMessage = null
          this.errorMessage = null
        }, 5000)
      },
    },
  }
</script>
